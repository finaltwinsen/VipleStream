// §VR-XR-PORT（2026-12-08）viple_xr_probe_d3d11 —— Windows 上驗 viple_openxr.dll 的 D3D11（DXVK）binding 的小程式。
//
// 照 OpenComposite 的用法走一遍（temp/agents 的 W2 研究：OpenOVR 的 DrvOpenXR／XrBackend）：
//   1. 用 xrGetD3D11GraphicsRequirementsKHR 的 LUID 挑 adapter，先用一個「暫時的」D3D11 裝置建 session、跑幾幀（不送層），
//      再照 OpenComposite 收 session 的方式（xrRequestExitSession → 收到 STOPPING 時 xrEndSession → EXITING → xrDestroySession）收掉；
//   2. 換一個新的 D3D11 裝置（＝遊戲的裝置）重建 session，每眼一個 swapchain（arraySize 1），每幀先在「遊戲的眼睛貼圖」上
//      畫測試圖樣（viple_xr_test_pattern.h：底色、漸層、移動方塊、幀號條碼），再 CopySubresourceRegion 進 swapchain 影像，
//      xrEndFrame 送一個投影層。接收端（recv/viple_vr_recv_win）從擷取到的像素解出幀號並逐位元組比對。
// D3D11 一律用 DXVK 的 d3d11.dll／dxgi.dll（--dxvk 指定的資料夾，以完整路徑載入，不放進系統或程式資料夾）；
// OpenXR loader 也以完整路徑載入（--loader），runtime 用 XR_RUNTIME_JSON 指定（由呼叫端在環境變數設好）。
// --native：改用系統的 D3D11（不是 DXVK），只驗 xrCreateSession 會回 XR_ERROR_GRAPHICS_DEVICE_INVALID。
// --draw（§VR-DUALGPU-WIN，2026-12-08）：移動方塊改用 D3D11 的繪圖（vertex／pixel shader、constant buffer、viewport＝方塊）
//   畫進眼睛貼圖，不用 UpdateSubresource。給異色瞳 layer 驗「每一個 draw 送哪張卡」：只有複製的話第二張卡只靠記憶體鏡像就對了。
//   shader 用系統的 d3dcompiler_47.dll 在執行時編譯（DXVK 吃 DXBC）。
//
// 用法：viple_xr_probe_d3d11 --loader <openxr_loader.dll> (--dxvk <DXVK 資料夾> | --native) [--frames N] [--warm N]
//        [--format rgba|bgra|bgrx|rgba-linear] [--mips N] [--filter 子字串] [--log-dir 資料夾] [--expect-eye WxH] [--expect-track] [--draw]
// 結束碼：0＝全部通過。
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../runtime/viple_xr_dxvk_interop.h"
#include "viple_xr_test_pattern.h"
#include "viple_xr_head_replay.h"

namespace {

  int g_fails = 0;

  void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
  }

  void check(bool ok, const char *what) {
    say("%-72s %s", what, ok ? "PASS" : "FAIL");
    if (!ok) g_fails++;
  }

  int64_t qpc_ns() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (c.QuadPart / f.QuadPart) * 1000000000ll + (c.QuadPart % f.QuadPart) * 1000000000ll / f.QuadPart;
  }

  std::wstring widen(const char *s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w((size_t) (n > 0 ? n : 1), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    w.resize(wcslen(w.c_str()));
    return w;
  }

  // ---------------------------------------------------------------- OpenXR 函式（經 loader 的 xrGetInstanceProcAddr 取）
#define XRF(n) PFN_##n p_##n = nullptr;
  XRF(xrGetInstanceProcAddr) XRF(xrEnumerateInstanceExtensionProperties) XRF(xrCreateInstance) XRF(xrDestroyInstance) XRF(xrGetSystem)
  XRF(xrGetSystemProperties) XRF(xrEnumerateViewConfigurationViews) XRF(xrGetD3D11GraphicsRequirementsKHR) XRF(xrCreateSession)
  XRF(xrDestroySession) XRF(xrBeginSession) XRF(xrEndSession) XRF(xrRequestExitSession) XRF(xrPollEvent) XRF(xrCreateReferenceSpace)
  XRF(xrDestroySpace) XRF(xrLocateSpace) XRF(xrLocateViews) XRF(xrEnumerateSwapchainFormats) XRF(xrCreateSwapchain) XRF(xrDestroySwapchain)
  XRF(xrEnumerateSwapchainImages) XRF(xrAcquireSwapchainImage) XRF(xrWaitSwapchainImage) XRF(xrReleaseSwapchainImage) XRF(xrWaitFrame)
  XRF(xrBeginFrame) XRF(xrEndFrame) XRF(xrResultToString) XRF(xrConvertWin32PerformanceCounterToTimeKHR) XRF(xrConvertTimeToWin32PerformanceCounterKHR)
#undef XRF

  XrInstance g_inst = XR_NULL_HANDLE;

  const char *rs(XrResult r) {
    static char buf[XR_MAX_RESULT_STRING_SIZE];
    if (p_xrResultToString && g_inst && p_xrResultToString(g_inst, r, buf) == XR_SUCCESS) return buf;
    snprintf(buf, sizeof(buf), "XrResult(%d)", (int) r);
    return buf;
  }

#define CHK(x) \
  do { \
    const XrResult r_ = (x); \
    if (XR_FAILED(r_)) { \
      say("FAIL %s -> %s (line %d)", #x, rs(r_), __LINE__); \
      return false; \
    } \
  } while (0)

  template<class Fn>
  bool get_fn(XrInstance inst, const char *name, Fn *out) {
    PFN_xrVoidFunction f = nullptr;
    const XrResult r = p_xrGetInstanceProcAddr(inst, name, &f);
    *out = reinterpret_cast<Fn>(f);
    if (XR_FAILED(r) || !f) {
      say("FAIL xrGetInstanceProcAddr(%s) -> %d", name, (int) r);
      return false;
    }
    return true;
  }

  // ---------------------------------------------------------------- 參數
  struct Args {
    std::string loader, dxvk, log_dir, filter;
    bool native = false;
    int frames = 400, warm = 30, mips = 1;
    std::string format = "rgba";
    uint32_t expect_w = 0, expect_h = 0;
    bool expect_track = false;
    bool draw_square = false;  // --draw
    std::string head_replay;  // --head-replay <a|b|lan>
    bool head_replay_on = true;  // [on|off]
  } A;

  // 圖樣的格式：DXGI 格式與是否 BGR 順序
  struct Fmt {
    DXGI_FORMAT dxgi;
    bool bgr;
  };

  Fmt pick_format(const std::string &f) {
    if (f == "bgra") return {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, true};
    if (f == "bgrx") return {DXGI_FORMAT_B8G8R8X8_UNORM, true};
    if (f == "rgba-linear") return {DXGI_FORMAT_R8G8B8A8_UNORM, false};
    return {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, false};
  }

  // ---------------------------------------------------------------- D3D11
  HMODULE g_dxgi = nullptr, g_d3d11 = nullptr;

  bool load_d3d() {
    if (A.native) {
      // 系統的 D3D11（程式資料夾裡沒有 d3d11.dll 時就是 System32 那一份）
      wchar_t sys[MAX_PATH];
      GetSystemDirectoryW(sys, MAX_PATH);
      g_dxgi = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
      g_d3d11 = LoadLibraryW((std::wstring(sys) + L"\\d3d11.dll").c_str());
    } else {
      // DXVK：以完整路徑載入，之後 GetModuleHandle("dxgi.dll") 拿到的就是它（runtime 也是這樣找）
      g_dxgi = LoadLibraryExW(widen((A.dxvk + "\\dxgi.dll").c_str()).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      g_d3d11 = LoadLibraryExW(widen((A.dxvk + "\\d3d11.dll").c_str()).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!g_dxgi || !g_d3d11) {
      say("FAIL 載入 dxgi.dll／d3d11.dll（%s）error %lu", A.native ? "system" : A.dxvk.c_str(), (unsigned long) GetLastError());
      return false;
    }
    wchar_t p1[MAX_PATH], p2[MAX_PATH];
    GetModuleFileNameW(g_dxgi, p1, MAX_PATH);
    GetModuleFileNameW(g_d3d11, p2, MAX_PATH);
    say("[d3d] dxgi=%ls", p1);
    say("[d3d] d3d11=%ls", p2);
    return true;
  }

  ID3D11Device *make_device(LUID luid, ID3D11DeviceContext **ctx) {
    using CreateFactoryFn = HRESULT(WINAPI *)(REFIID, void **);
    auto create_factory = reinterpret_cast<CreateFactoryFn>(reinterpret_cast<void *>(GetProcAddress(g_dxgi, "CreateDXGIFactory1")));
    auto create_device = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(reinterpret_cast<void *>(GetProcAddress(g_d3d11, "D3D11CreateDevice")));
    IDXGIFactory1 *fac = nullptr;
    if (!create_factory || !create_device || FAILED(create_factory(__uuidof(IDXGIFactory1), (void **) &fac))) {
      say("FAIL CreateDXGIFactory1／D3D11CreateDevice");
      return nullptr;
    }
    IDXGIAdapter1 *ad = nullptr, *pick = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) {
      DXGI_ADAPTER_DESC1 d;
      ad->GetDesc1(&d);
      if (!pick && d.AdapterLuid.LowPart == luid.LowPart && d.AdapterLuid.HighPart == luid.HighPart) {
        pick = ad;
        say("[d3d] adapter %u '%ls' 符合 runtime 給的 LUID %08lx:%08lx", i, d.Description, (unsigned long) luid.HighPart, (unsigned long) luid.LowPart);
      } else {
        ad->Release();
      }
    }
    fac->Release();
    if (!pick) {
      say("FAIL 找不到 LUID %08lx:%08lx 的 adapter", (unsigned long) luid.HighPart, (unsigned long) luid.LowPart);
      return nullptr;
    }
    ID3D11Device *dev = nullptr;
    D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0}, got;
    const HRESULT hr = create_device(pick, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, want, 2, D3D11_SDK_VERSION, &dev, &got, ctx);
    pick->Release();
    if (FAILED(hr)) {
      say("FAIL D3D11CreateDevice hr=0x%08lx", (unsigned long) hr);
      return nullptr;
    }
    IDXGIVkInteropDevice *iop = nullptr;
    const bool dxvk = SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIVkInteropDevice), (void **) &iop)) && iop;
    if (iop) iop->Release();
    say("[d3d] D3D11 裝置 featureLevel=0x%x %s", (unsigned) got, dxvk ? "（DXVK）" : "（不是 DXVK）");
    return dev;
  }

  // ---------------------------------------------------------------- 事件
  XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;

  bool pump(XrSession s) {
    for (;;) {
      XrEventDataBuffer ev {XR_TYPE_EVENT_DATA_BUFFER};
      const XrResult r = p_xrPollEvent(g_inst, &ev);
      if (r == XR_EVENT_UNAVAILABLE) return true;
      CHK(r);
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto *e = (XrEventDataSessionStateChanged *) &ev;
        if (e->session != s) continue;
        g_state = e->state;
        if (e->state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi {XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          CHK(p_xrBeginSession(s, &bi));
        } else if (e->state == XR_SESSION_STATE_STOPPING) {
          CHK(p_xrEndSession(s));
        }
      }
    }
  }

  // ---------------------------------------------------------------- 一個 session
  struct EyeTex {
    ID3D11Texture2D *base = nullptr;  // 不隨幀變的部分（底色＋漸層）
    ID3D11Texture2D *game = nullptr;  // 「遊戲的眼睛貼圖」：每幀 base＋方塊＋條碼
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> imgs;
  };

  void to_format(uint8_t px[4], bool bgr) {
    if (bgr) std::swap(px[0], px[2]);
  }

  // --draw：方塊用一次 draw 畫（全螢幕三角形＋viewport 限在方塊，pixel shader 輸出 constant buffer 的顏色）
  struct SquareDraw {
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11Buffer *cb = nullptr;
    ID3D11RenderTargetView *rtv[2] {};
    void release() {
      for (auto *r : rtv)
        if (r) r->Release();
      if (cb) cb->Release();
      if (ps) ps->Release();
      if (vs) vs->Release();
      *this = SquareDraw {};
    }
  };

  const char kSquareHlsl[] = "cbuffer C : register(b0) { float4 col; };\n"
                             "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
                             "  float2 p = float2((id << 1) & 2, id & 2);\n"
                             "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
                             "}\n"
                             "float4 ps(float4 pos : SV_Position) : SV_Target { return col; }\n";

  bool square_draw_init(ID3D11Device *dev, ID3D11Texture2D *const tex[2], SquareDraw &sd) {
    static pD3DCompile compile = [] {
      HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
      return m ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(m, "D3DCompile"))) : nullptr;
    }();
    if (!compile) {
      say("FAIL --draw：載入不了 d3dcompiler_47.dll 的 D3DCompile");
      return false;
    }
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    HRESULT hr = compile(kSquareHlsl, sizeof(kSquareHlsl) - 1, "square", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err);
    if (SUCCEEDED(hr)) hr = compile(kSquareHlsl, sizeof(kSquareHlsl) - 1, "square", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err);
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &sd.vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &sd.ps);
    if (err) {
      say("  --draw shader 編譯訊息：%.*s", (int) err->GetBufferSize(), (const char *) err->GetBufferPointer());
      err->Release();
    }
    if (vsb) vsb->Release();
    if (psb) psb->Release();
    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&bd, nullptr, &sd.cb);
    for (int e = 0; e < 2 && SUCCEEDED(hr); e++) hr = dev->CreateRenderTargetView(tex[e], nullptr, &sd.rtv[e]);
    if (FAILED(hr)) {
      say("FAIL --draw 建 shader／constant buffer／RTV hr=0x%08lx", (unsigned long) hr);
      sd.release();
      return false;
    }
    return true;
  }

  // 第 e 眼的方塊：顏色是邏輯上的 RGBA（RTV 的格式自己處理 BGR 順序與 sRGB；0 與 1 兩端換算後一定是 0／255）
  void square_draw(ID3D11DeviceContext *ctx, SquareDraw &sd, uint32_t e, const D3D11_BOX &box) {
    uint8_t c[4];
    viple_test::square_color(e, c);
    const float col[4] = {c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f};
    ctx->UpdateSubresource(sd.cb, 0, nullptr, col, 0, 0);
    D3D11_VIEWPORT vp {(float) box.left, (float) box.top, (float) (box.right - box.left), (float) (box.bottom - box.top), 0.0f, 1.0f};
    ctx->OMSetRenderTargets(1, &sd.rtv[e], nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(sd.vs, nullptr, 0);
    ctx->PSSetShader(sd.ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &sd.cb);
    ctx->Draw(3, 0);
    ID3D11RenderTargetView *none = nullptr;
    ctx->OMSetRenderTargets(1, &none, nullptr);
  }

  bool run_session(ID3D11Device *dev, ID3D11DeviceContext *ctx, XrSystemId sys, uint32_t w, uint32_t h, int frames, bool draw, const char *tag) {
    say("== session %s：%d 幀，%s", tag, frames, draw ? "每眼一個 swapchain、送投影層" : "不送層（OpenComposite 的暫時 session）");
    XrGraphicsBindingD3D11KHR gb {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    gb.device = dev;
    XrSessionCreateInfo sci {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = sys;
    XrSession s = XR_NULL_HANDLE;
    CHK(p_xrCreateSession(g_inst, &sci, &s));
    g_state = XR_SESSION_STATE_UNKNOWN;
    XrSpace local = XR_NULL_HANDLE, stage = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrReferenceSpaceCreateInfo rci {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rci.poseInReferenceSpace.orientation.w = 1;
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    CHK(p_xrCreateReferenceSpace(s, &rci, &local));
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    CHK(p_xrCreateReferenceSpace(s, &rci, &stage));
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    CHK(p_xrCreateReferenceSpace(s, &rci, &view));

    const Fmt fmt = pick_format(A.format);
    EyeTex eye[2];
    if (draw) {
      uint32_t nf = 0;
      CHK(p_xrEnumerateSwapchainFormats(s, 0, &nf, nullptr));
      std::vector<int64_t> fl(nf);
      CHK(p_xrEnumerateSwapchainFormats(s, nf, &nf, fl.data()));
      std::string list;
      bool have = false;
      for (int64_t f : fl) {
        list += std::to_string((long long) f) + " ";
        have = have || f == (int64_t) fmt.dxgi;
      }
      say("[xr] swapchain 格式（DXGI）：%s", list.c_str());
      for (int64_t want : {(int64_t) DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, (int64_t) DXGI_FORMAT_R8G8B8A8_UNORM, (int64_t) DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                           (int64_t) DXGI_FORMAT_B8G8R8A8_UNORM, (int64_t) DXGI_FORMAT_B8G8R8X8_UNORM}) {
        char what[96];
        snprintf(what, sizeof(what), "  格式清單包含 OpenComposite 會要的 DXGI %lld", (long long) want);
        check(std::find(fl.begin(), fl.end(), want) != fl.end(), what);
      }
      if (!have) {
        say("FAIL 這次要用的格式 %d 不在清單裡", (int) fmt.dxgi);
        return false;
      }
      // 不變的部分：底色＋漸層（整張一次上傳）
      std::vector<uint8_t> basepx((size_t) w * h * 4);
      for (uint32_t e = 0; e < 2; e++) {
        for (uint32_t y = 0; y < h; y++) {
          for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = &basepx[((size_t) y * w + x) * 4];
            viple_test::base_pixel(e, x, y, p);
            to_format(p, fmt.bgr);
          }
        }
        D3D11_TEXTURE2D_DESC td {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt.dxgi;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init {basepx.data(), w * 4, 0};
        HRESULT hr = dev->CreateTexture2D(&td, &init, &eye[e].base);
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&td, nullptr, &eye[e].game);
        if (FAILED(hr)) {
          say("FAIL 建眼睛貼圖 hr=0x%08lx", (unsigned long) hr);
          return false;
        }
        XrSwapchainCreateInfo ci {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = fmt.dxgi;
        ci.sampleCount = 1;
        ci.width = w;
        ci.height = h;
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = (uint32_t) A.mips;
        CHK(p_xrCreateSwapchain(s, &ci, &eye[e].sc));
        uint32_t ni = 0;
        CHK(p_xrEnumerateSwapchainImages(eye[e].sc, 0, &ni, nullptr));
        eye[e].imgs.assign(ni, XrSwapchainImageD3D11KHR {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        CHK(p_xrEnumerateSwapchainImages(eye[e].sc, ni, &ni, (XrSwapchainImageBaseHeader *) eye[e].imgs.data()));
        D3D11_TEXTURE2D_DESC sd {};
        eye[e].imgs[0].texture->GetDesc(&sd);
        say("[xr] 眼 %u swapchain：%u 張影像，貼圖 %ux%u fmt=%d mips=%u array=%u bind=0x%x", e, ni, sd.Width, sd.Height, (int) sd.Format, sd.MipLevels, sd.ArraySize, sd.BindFlags);
      }
    }

    // 等 READY（pump 裡會 xrBeginSession）
    for (int i = 0; i < 100 && g_state != XR_SESSION_STATE_FOCUSED; i++) {
      if (!pump(s)) return false;
      if (g_state != XR_SESSION_STATE_FOCUSED) Sleep(5);
    }
    if (g_state != XR_SESSION_STATE_FOCUSED) {
      say("FAIL session 沒有進到 FOCUSED（state=%d）", (int) g_state);
      return false;
    }

    std::vector<uint8_t> sq((size_t) viple_test::kSquare * viple_test::kSquare * 4), code((size_t) viple_test::kCodeCell * viple_test::kCodeBits * viple_test::kCodeCell * 4);
    SquareDraw sqd;
    if (draw && A.draw_square) {
      ID3D11Texture2D *const games[2] = {eye[0].game, eye[1].game};
      if (!square_draw_init(dev, games, sqd)) return false;
      say("[d3d] --draw：方塊用 D3D11 的 draw 畫（每眼每幀一次）");
    }
    std::vector<int64_t> periods;
    int64_t last_wait = 0;
    bool track_checked = false;
    for (int f = 1; f <= frames; f++) {
      if (!pump(s)) return false;
      XrFrameState fs {XR_TYPE_FRAME_STATE};
      CHK(p_xrWaitFrame(s, nullptr, &fs));
      const int64_t now = qpc_ns();
      if (last_wait) periods.push_back(now - last_wait);
      last_wait = now;
      CHK(p_xrBeginFrame(s, nullptr));
      if (!draw) {
        XrFrameEndInfo fe {XR_TYPE_FRAME_END_INFO};
        fe.displayTime = fs.predictedDisplayTime;
        fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        CHK(p_xrEndFrame(s, &fe));
        continue;
      }
      XrViewLocateInfo vli {XR_TYPE_VIEW_LOCATE_INFO};
      vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      vli.displayTime = fs.predictedDisplayTime;
      vli.space = local;
      XrViewState vs {XR_TYPE_VIEW_STATE};
      XrView views[2] {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      uint32_t nv = 0;
      CHK(p_xrLocateViews(s, &vli, &vs, 2, &nv, views));
      XrCompositionLayerProjectionView pv[2] {};
      for (uint32_t e = 0; e < 2; e++) {
        // 遊戲畫這一眼：base → game，再疊方塊與條碼（都是 D3D11 的指令，交給 DXVK）
        ctx->CopySubresourceRegion(eye[e].game, 0, 0, 0, 0, eye[e].base, 0, nullptr);
        uint8_t c[4];
        viple_test::square_color(e, c);
        to_format(c, fmt.bgr);
        for (size_t i = 0; i < sq.size(); i += 4) memcpy(&sq[i], c, 4);
        uint32_t sx, sy;
        viple_test::square_pos((uint32_t) f, w, h, &sx, &sy);
        D3D11_BOX box {sx, sy, 0, sx + viple_test::kSquare, sy + viple_test::kSquare, 1};
        if (sqd.vs) square_draw(ctx, sqd, e, box);
        else ctx->UpdateSubresource(eye[e].game, 0, &box, sq.data(), viple_test::kSquare * 4, 0);
        const uint64_t cv = viple_test::code_value((uint32_t) f, e);
        const uint32_t cw = viple_test::kCodeCell * viple_test::kCodeBits;
        for (uint32_t y = 0; y < viple_test::kCodeCell; y++) {
          for (uint32_t x = 0; x < cw; x++) {
            uint8_t *p = &code[((size_t) y * cw + x) * 4];
            viple_test::code_color(cv, x / viple_test::kCodeCell, p);
            to_format(p, fmt.bgr);
          }
        }
        D3D11_BOX cbox {viple_test::kCodeX, viple_test::kCodeY, 0, viple_test::kCodeX + cw, viple_test::kCodeY + viple_test::kCodeCell, 1};
        ctx->UpdateSubresource(eye[e].game, 0, &cbox, code.data(), cw * 4, 0);
        // OpenComposite 的 Submit：swapchain 影像 acquire → wait → CopySubresourceRegion → release
        uint32_t idx = 0;
        CHK(p_xrAcquireSwapchainImage(eye[e].sc, nullptr, &idx));
        XrSwapchainImageWaitInfo wi {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        CHK(p_xrWaitSwapchainImage(eye[e].sc, &wi));
        ctx->CopySubresourceRegion(eye[e].imgs[idx].texture, D3D11CalcSubresource(0, 0, (UINT) A.mips), 0, 0, 0, eye[e].game, 0, nullptr);
        CHK(p_xrReleaseSwapchainImage(eye[e].sc, nullptr));
        pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        pv[e].pose = views[e].pose;
        pv[e].fov = views[e].fov;
        pv[e].subImage.swapchain = eye[e].sc;
        pv[e].subImage.imageRect = {{0, 0}, {(int32_t) w, (int32_t) h}};
        pv[e].subImage.imageArrayIndex = 0;
      }
      XrCompositionLayerProjection proj {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
      proj.space = local;
      proj.viewCount = 2;
      proj.views = pv;
      const XrCompositionLayerBaseHeader *layers[] = {(const XrCompositionLayerBaseHeader *) &proj};
      XrFrameEndInfo fe {XR_TYPE_FRAME_END_INFO};
      fe.displayTime = fs.predictedDisplayTime;
      fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      fe.layerCount = 1;
      fe.layers = layers;
      CHK(p_xrEndFrame(s, &fe));
      // 追蹤：server（接收端）寫進 tracking 的頭部姿態，經 runtime 讀回來應該一模一樣（速度是 0，外插不動）
      if (!track_checked && f == frames / 2) {
        track_checked = true;
        XrSpaceLocation loc {XR_TYPE_SPACE_LOCATION};
        CHK(p_xrLocateSpace(view, stage, fs.predictedDisplayTime, &loc));
        say("[xr] 頭部（VIEW 在 STAGE）pos=%.4f,%.4f,%.4f rot=%.4f,%.4f,%.4f,%.4f flags=0x%llx", loc.pose.position.x, loc.pose.position.y, loc.pose.position.z,
          loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w, (unsigned long long) loc.locationFlags);
        if (A.expect_track) {
          // 跟 recv/viple_vr_recv_win.cpp 寫的值一致：pos (0.1, 1.55, -0.2)、繞 Y 轉 30 度
          const float qy = (float) std::sin(M_PI / 12.0), qw = (float) std::cos(M_PI / 12.0);
          const bool ok = std::fabs(loc.pose.position.x - 0.1f) < 1e-4f && std::fabs(loc.pose.position.y - 1.55f) < 1e-4f && std::fabs(loc.pose.position.z + 0.2f) < 1e-4f &&
                          std::fabs(loc.pose.orientation.y - qy) < 1e-4f && std::fabs(loc.pose.orientation.w - qw) < 1e-4f;
          check(ok, "  頭部姿態＝接收端寫進 tracking 的值（server→runtime 的唯讀共享區）");
        }
      }
    }
    if (!periods.empty()) {
      std::vector<int64_t> p = periods;
      std::sort(p.begin(), p.end());
      double sum = 0;
      for (int64_t v : p) sum += (double) v;
      const double avg = sum / (double) p.size();
      say("[xr] xrWaitFrame 間隔：平均 %.3f ms（%.2f Hz） p50 %.3f p99 %.3f 最大 %.3f ms", avg / 1e6, 1e9 / avg, (double) p[p.size() / 2] / 1e6,
        (double) p[p.size() * 99 / 100] / 1e6, (double) p.back() / 1e6);
    }

    // OpenComposite 收 session 的方式
    CHK(p_xrRequestExitSession(s));
    for (int i = 0; i < 200 && g_state != XR_SESSION_STATE_EXITING; i++) {
      if (!pump(s)) return false;
      if (g_state != XR_SESSION_STATE_EXITING) Sleep(5);
    }
    check(g_state == XR_SESSION_STATE_EXITING, "  xrRequestExitSession → STOPPING → xrEndSession → EXITING");
    sqd.release();
    for (EyeTex &e : eye) {
      if (e.sc) CHK(p_xrDestroySwapchain(e.sc));
      if (e.base) e.base->Release();
      if (e.game) e.game->Release();
    }
    CHK(p_xrDestroySpace(local));
    CHK(p_xrDestroySpace(stage));
    CHK(p_xrDestroySpace(view));
    const int64_t t0 = qpc_ns();
    CHK(p_xrDestroySession(s));
    say("[xr] xrDestroySession %.1f ms", (double) (qpc_ns() - t0) / 1e6);
    return true;
  }

  // §VR-HEAD-SMOOTH：--head-replay <a|b|lan> [on|off]（Windows runtime、DXVK 的 D3D11 裝置）
  bool run_head_replay(ID3D11Device *dev, XrSystemId sys, const char *mode, bool on) {
    const vr_head_replay::row_t *rows = nullptr;
    size_t nrows = 0;
    if (!vr_head_probe::pick_rows(mode, rows, nrows)) return false;
    const std::string dir = viple_xr::plat::runtime_dir();
    viple_xr::plat::ensure_dir(dir);
    auto *trk = (viple_xr::TrackShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("tracking"), viple_xr::kTrackMapBytes, true);
    if (!trk) {
      say("FAIL head-replay：tracking 共享檔開不了");
      return false;
    }
    viple_xr::TrackShm empty {};
    empty.magic = viple_xr::kTrackMagic;
    empty.version = viple_xr::kTrackVersion;
    vr_head_probe::publish_track(trk, empty);

    XrGraphicsBindingD3D11KHR gb {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    gb.device = dev;
    XrSessionCreateInfo sci {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = sys;
    XrSession s = XR_NULL_HANDLE;
    CHK(p_xrCreateSession(g_inst, &sci, &s));
    g_state = XR_SESSION_STATE_UNKNOWN;
    for (int i = 0; i < 100 && g_state != XR_SESSION_STATE_FOCUSED; i++) {
      if (!pump(s)) return false;
      if (g_state != XR_SESSION_STATE_FOCUSED) Sleep(5);
    }
    if (g_state != XR_SESSION_STATE_FOCUSED) {
      say("FAIL head-replay session 沒有進到 FOCUSED（state=%d）", (int) g_state);
      return false;
    }
    XrReferenceSpaceCreateInfo rci {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rci.poseInReferenceSpace.orientation.w = 1;
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    XrSpace stage = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    CHK(p_xrCreateReferenceSpace(s, &rci, &stage));
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    CHK(p_xrCreateReferenceSpace(s, &rci, &view));

    const viple_xr::StampShm *stamp = (const viple_xr::StampShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("stamp"),
                                                                                                  viple_xr::kTrackMapBytes, false);
    vr_head_probe::Accum acc;
    vr_head_probe::Check chk;
    uint64_t writes = 0;
    size_t row_idx = 0;
    const int64_t started = qpc_ns();
    while (qpc_ns() - started < vr_head_probe::kReplayNs) {
      if (!pump(s)) return false;
      XrFrameState fs {XR_TYPE_FRAME_STATE};
      CHK(p_xrWaitFrame(s, nullptr, &fs));
      CHK(p_xrBeginFrame(s, nullptr));
      if (acc.ref_ns == 0) acc.ref_ns = fs.predictedDisplayTime;
      const vr_head_replay::row_t &row = rows[row_idx % nrows];
      row_idx++;
      writes++;
      const int64_t sample_ns = fs.predictedDisplayTime - (int64_t) row.extrap_us * 1000ll;
      const viple_xr::TrackShm sm = vr_head_probe::make_sample(fs.predictedDisplayTime, sample_ns, acc.ref_ns, writes, (uint32_t) writes, on, 0.7f, qpc_ns());
      vr_head_probe::publish_track(trk, sm);

      XrViewLocateInfo li {XR_TYPE_VIEW_LOCATE_INFO};
      li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      li.displayTime = fs.predictedDisplayTime;
      li.space = stage;
      XrViewState vs {XR_TYPE_VIEW_STATE};
      XrView views[2] {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      uint32_t nv = 0;
      CHK(p_xrLocateViews(s, &li, &vs, 2, &nv, views));
      XrSpaceLocation loc {XR_TYPE_SPACE_LOCATION};
      CHK(p_xrLocateSpace(view, stage, fs.predictedDisplayTime, &loc));
      const float mx = (views[0].pose.position.x + views[1].pose.position.x) * 0.5f;
      const float my = (views[0].pose.position.y + views[1].pose.position.y) * 0.5f;
      const float mz = (views[0].pose.position.z + views[1].pose.position.z) * 0.5f;
      if (!(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) || !vr_head_probe::near3(loc.pose.position.x, loc.pose.position.y, loc.pose.position.z, mx, my, mz, 1e-5))
        chk.bad_space++;

      XrFrameEndInfo fe {XR_TYPE_FRAME_END_INFO};
      fe.displayTime = fs.predictedDisplayTime;
      fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      CHK(p_xrEndFrame(s, &fe));

      if (!stamp)
        stamp = (const viple_xr::StampShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("stamp"), viple_xr::kTrackMapBytes, false);
      viple_xr::StampShm st {};
      if (!stamp || !vr_head_probe::read_stamp(stamp, st)) {
        chk.stamp_missing++;
      } else {
        if (!vr_head_probe::near3(st.pos[0], st.pos[1], st.pos[2], loc.pose.position.x, loc.pose.position.y, loc.pose.position.z, 1e-6)) chk.bad_stamp++;
        if (st.tick != chk.frames + 1 || st.sample_id != (uint32_t) writes) chk.bad_tick++;
      }
      acc.add(fs.predictedDisplayTime, loc.pose.position.x, loc.pose.position.y);
      chk.frames++;
    }
    if (acc.ref_ns == 0) return false;
    acc.print(mode, on);
    const int rc = vr_head_probe::finish_checks(chk);

    CHK(p_xrRequestExitSession(s));
    for (int i = 0; i < 200 && g_state != XR_SESSION_STATE_EXITING; i++) {
      if (!pump(s)) return false;
      if (g_state != XR_SESSION_STATE_EXITING) Sleep(5);
    }
    CHK(p_xrDestroySpace(view));
    CHK(p_xrDestroySpace(stage));
    CHK(p_xrDestroySession(s));
    return rc == 0;
  }

  bool parse(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
      const std::string a = argv[i];
      auto val = [&](std::string *out) {
        if (i + 1 >= argc) return false;
        *out = argv[++i];
        return true;
      };
      std::string v;
      if (a == "--loader" && val(&v)) A.loader = v;
      else if (a == "--dxvk" && val(&v)) A.dxvk = v;
      else if (a == "--native") A.native = true;
      else if (a == "--frames" && val(&v)) A.frames = atoi(v.c_str());
      else if (a == "--warm" && val(&v)) A.warm = atoi(v.c_str());
      else if (a == "--mips" && val(&v)) A.mips = std::max(1, atoi(v.c_str()));
      else if (a == "--format" && val(&v)) A.format = v;
      else if (a == "--filter" && val(&v)) A.filter = v;
      else if (a == "--log-dir" && val(&v)) A.log_dir = v;
      else if (a == "--expect-eye" && val(&v)) sscanf(v.c_str(), "%ux%u", &A.expect_w, &A.expect_h);
      else if (a == "--expect-track") A.expect_track = true;
      else if (a == "--draw") A.draw_square = true;
      else if (a == "--head-replay" && val(&v)) {
        A.head_replay = v;
        if (i + 1 < argc && (!strcmp(argv[i + 1], "on") || !strcmp(argv[i + 1], "off"))) A.head_replay_on = !strcmp(argv[++i], "on");
      } else {
        fprintf(stderr, "unknown or incomplete argument: %s\n", a.c_str());
        return false;
      }
    }
    return !A.loader.empty() && (A.native || !A.dxvk.empty());
  }

  bool run() {
    // DXVK 的設定只放這個行程的環境變數（不碰系統）
    if (!A.log_dir.empty()) {
      SetEnvironmentVariableA("DXVK_LOG_PATH", A.log_dir.c_str());
      SetEnvironmentVariableA("DXVK_STATE_CACHE_PATH", A.log_dir.c_str());
    }
    if (!A.filter.empty()) SetEnvironmentVariableA("DXVK_FILTER_DEVICE_NAME", A.filter.c_str());
    if (!load_d3d()) return false;
    HMODULE ldr = LoadLibraryExW(widen(A.loader.c_str()).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!ldr) {
      say("FAIL 載入 OpenXR loader %s error %lu", A.loader.c_str(), (unsigned long) GetLastError());
      return false;
    }
    p_xrGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(reinterpret_cast<void *>(GetProcAddress(ldr, "xrGetInstanceProcAddr")));
    if (!p_xrGetInstanceProcAddr) return false;
    if (!get_fn(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &p_xrEnumerateInstanceExtensionProperties)) return false;
    if (!get_fn(XR_NULL_HANDLE, "xrCreateInstance", &p_xrCreateInstance)) return false;
    uint32_t ne = 0;
    CHK(p_xrEnumerateInstanceExtensionProperties(nullptr, 0, &ne, nullptr));
    std::vector<XrExtensionProperties> ext(ne, {XR_TYPE_EXTENSION_PROPERTIES});
    CHK(p_xrEnumerateInstanceExtensionProperties(nullptr, ne, &ne, ext.data()));
    bool has_d3d = false, has_qpc = false;
    std::string el;
    for (auto &e : ext) {
      el += std::string(e.extensionName) + " ";
      has_d3d = has_d3d || !strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
      has_qpc = has_qpc || !strcmp(e.extensionName, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    }
    say("[xr] runtime 擴充：%s", el.c_str());
    check(has_d3d && has_qpc, "runtime 提供 XR_KHR_D3D11_enable 與 XR_KHR_win32_convert_performance_counter_time");
    if (!has_d3d) return false;
    const char *want[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME};
    XrInstanceCreateInfo ici {XR_TYPE_INSTANCE_CREATE_INFO};
    snprintf(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName), "viple_xr_probe_d3d11");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = has_qpc ? 2 : 1;
    ici.enabledExtensionNames = want;
    CHK(p_xrCreateInstance(&ici, &g_inst));
#define GF(n) \
  if (!get_fn(g_inst, #n, &p_##n)) return false;
    GF(xrDestroyInstance) GF(xrGetSystem) GF(xrGetSystemProperties) GF(xrEnumerateViewConfigurationViews) GF(xrGetD3D11GraphicsRequirementsKHR) GF(xrCreateSession)
    GF(xrDestroySession) GF(xrBeginSession) GF(xrEndSession) GF(xrRequestExitSession) GF(xrPollEvent) GF(xrCreateReferenceSpace) GF(xrDestroySpace)
    GF(xrLocateSpace) GF(xrLocateViews) GF(xrEnumerateSwapchainFormats) GF(xrCreateSwapchain) GF(xrDestroySwapchain) GF(xrEnumerateSwapchainImages)
    GF(xrAcquireSwapchainImage) GF(xrWaitSwapchainImage) GF(xrReleaseSwapchainImage) GF(xrWaitFrame) GF(xrBeginFrame) GF(xrEndFrame) GF(xrResultToString)
    GF(xrConvertWin32PerformanceCounterToTimeKHR) GF(xrConvertTimeToWin32PerformanceCounterKHR)
#undef GF
    XrSystemGetInfo sgi {XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    CHK(p_xrGetSystem(g_inst, &sgi, &sys));
    XrSystemProperties sp {XR_TYPE_SYSTEM_PROPERTIES};
    CHK(p_xrGetSystemProperties(g_inst, sys, &sp));
    XrViewConfigurationView vcv[2] {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t nv = 0;
    CHK(p_xrEnumerateViewConfigurationViews(g_inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vcv));
    const uint32_t w = vcv[0].recommendedImageRectWidth, h = vcv[0].recommendedImageRectHeight;
    say("[xr] system='%s' 每眼建議 %ux%u", sp.systemName, w, h);
    if (A.expect_w) check(w == A.expect_w && h == A.expect_h, "每眼尺寸＝server（接收端）在握手給的值");

    // 時間換算：QPC → XrTime → QPC 應該回到原值（誤差 ≤ 1 個 tick）
    if (has_qpc) {
      LARGE_INTEGER q, q2 {};
      QueryPerformanceCounter(&q);
      XrTime t = 0;
      CHK(p_xrConvertWin32PerformanceCounterToTimeKHR(g_inst, &q, &t));
      CHK(p_xrConvertTimeToWin32PerformanceCounterKHR(g_inst, t, &q2));
      check(std::llabs((long long) (q2.QuadPart - q.QuadPart)) <= 1 && std::llabs((long long) (t - qpc_ns())) < 50000000ll,
        "XR_KHR_win32_convert_performance_counter_time 來回換算一致、XrTime≈QPC 的 ns");
    }

    XrGraphicsRequirementsD3D11KHR req {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    CHK(p_xrGetD3D11GraphicsRequirementsKHR(g_inst, sys, &req));
    say("[xr] D3D11 需求：LUID %08lx:%08lx minFeatureLevel=0x%x", (unsigned long) req.adapterLuid.HighPart, (unsigned long) req.adapterLuid.LowPart, (unsigned) req.minFeatureLevel);

    if (!A.head_replay.empty()) {
      ID3D11DeviceContext *ctx = nullptr;
      ID3D11Device *dev = make_device(req.adapterLuid, &ctx);
      if (!dev) return false;
      const bool ok = run_head_replay(dev, sys, A.head_replay.c_str(), A.head_replay_on);
      ctx->Release();
      dev->Release();
      if (!ok) return false;
    } else if (A.native) {
      ID3D11DeviceContext *ctx = nullptr;
      ID3D11Device *dev = make_device(req.adapterLuid, &ctx);
      if (!dev) return false;
      XrGraphicsBindingD3D11KHR gb {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
      gb.device = dev;
      XrSessionCreateInfo sci {XR_TYPE_SESSION_CREATE_INFO};
      sci.next = &gb;
      sci.systemId = sys;
      XrSession s = XR_NULL_HANDLE;
      const XrResult r = p_xrCreateSession(g_inst, &sci, &s);
      say("[xr] 原生 D3D11 裝置 xrCreateSession -> %s", rs(r));
      check(r == XR_ERROR_GRAPHICS_DEVICE_INVALID, "不是 DXVK 的 D3D11 裝置被拒絕（XR_ERROR_GRAPHICS_DEVICE_INVALID）");
      if (XR_SUCCEEDED(r)) p_xrDestroySession(s);
      ctx->Release();
      dev->Release();
    } else {
      // 1. OpenComposite 的暫時 session（暫時的裝置）
      ID3D11DeviceContext *ctxA = nullptr;
      ID3D11Device *devA = make_device(req.adapterLuid, &ctxA);
      if (!devA) return false;
      const bool okA = run_session(devA, ctxA, sys, w, h, A.warm, false, "A（暫時的裝置）");
      ctxA->Release();
      devA->Release();
      if (!okA) return false;
      // 2. 遊戲的裝置
      ID3D11DeviceContext *ctxB = nullptr;
      ID3D11Device *devB = make_device(req.adapterLuid, &ctxB);
      if (!devB) return false;
      const bool okB = run_session(devB, ctxB, sys, w, h, A.frames, true, "B（遊戲的裝置）");
      ctxB->ClearState();
      ctxB->Flush();
      ctxB->Release();
      const ULONG left = devB->Release();
      say("[d3d] 遊戲的裝置釋放後剩下的參照：%lu", (unsigned long) left);
      if (!okB) return false;
    }
    const int64_t t0 = qpc_ns();
    CHK(p_xrDestroyInstance(g_inst));
    say("[xr] xrDestroyInstance %.1f ms", (double) (qpc_ns() - t0) / 1e6);
    g_inst = XR_NULL_HANDLE;
    return true;
  }

}  // namespace

int main(int argc, char **argv) {
  if (!parse(argc, argv)) {
    fprintf(stderr, "usage: viple_xr_probe_d3d11 --loader <openxr_loader.dll> (--dxvk <dir> | --native) [--frames N] [--warm N] [--format rgba|bgra|bgrx|rgba-linear]\n"
                    "       [--mips N] [--filter NAME] [--log-dir DIR] [--expect-eye WxH] [--expect-track] [--draw] [--head-replay <a|b|lan> [on|off]]\n");
    return 2;
  }
  const bool ok = run();
  say("RESULT %s (fails=%d)", ok && g_fails == 0 ? "PASS" : "FAIL", g_fails + (ok ? 0 : 1));
  return ok && g_fails == 0 ? 0 : 1;
}
