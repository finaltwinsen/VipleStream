/**
 * @file tools/palvr_probe/palvr_probe.cpp
 * @brief §PALVR-DIRECT 第 1 期探針。扮演注入元件：連上 server、讀姿態、把左右眼條碼畫進共享貼圖。
 *
 * 獨立於 Sunshine 建置（MSVC）。server 端要開 vr_dev_palvr_barcode，或有一場直接提交在擷取，
 * slot 才會被交還。log 用英文、標記 [PALVR-PROBE]。不印 handle。
 */
#ifndef NOMINMAX
  #define NOMINMAX
#endif

#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <objbase.h>
#include <wtsapi32.h>

// Win10 1809+。舊 SDK 沒有這個巨集時自己定義，數值與 winnt.h 相同。
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
  #define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "palvr_abi.h"
#include "palvr_barcode.h"

namespace {

  constexpr int k_exit_ok = 0;
  constexpr int k_exit_handshake = 1;
  constexpr int k_exit_interop = 2;

  struct opt_t {
    int fps = 90;
    int eye = 64;
    int seconds = 40;
    int delay = 0;
    bool fail_interop = false;
    bool vanish = false;  ///< 跑完不送 BYE、直接結束行程：模擬遊戲異常消失（device removed、被結束）
    bool d3d12 = true;
    bool session_set = false;
    uint32_t session = 0;
    std::wstring adapter;
  };

  template<class T>
  struct com_ptr {
    T *p = nullptr;

    com_ptr() = default;
    com_ptr(const com_ptr &) = delete;
    com_ptr &operator=(const com_ptr &) = delete;
    com_ptr(com_ptr &&other) noexcept:
        p {other.p} {
      other.p = nullptr;
    }
    com_ptr &operator=(com_ptr &&other) noexcept {
      if (this != &other) {
        reset();
        p = other.p;
        other.p = nullptr;
      }
      return *this;
    }
    ~com_ptr() {
      reset();
    }

    void reset() {
      if (p) {
        p->Release();
        p = nullptr;
      }
    }

    T **put() {
      reset();
      return &p;
    }

    T *get() const {
      return p;
    }

    T *operator->() const {
      return p;
    }

    explicit operator bool() const {
      return p != nullptr;
    }
  };

  struct scoped_handle_t {
    HANDLE h = nullptr;

    scoped_handle_t() = default;
    explicit scoped_handle_t(HANDLE v):
        h {v == INVALID_HANDLE_VALUE ? nullptr : v} {
    }
    scoped_handle_t(const scoped_handle_t &) = delete;
    scoped_handle_t &operator=(const scoped_handle_t &) = delete;
    ~scoped_handle_t() {
      reset();
    }

    void reset(HANDLE v = nullptr) {
      if (h && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
      }
      h = v == INVALID_HANDLE_VALUE ? nullptr : v;
    }

    HANDLE get() const {
      return h;
    }

    explicit operator bool() const {
      return h != nullptr && h != INVALID_HANDLE_VALUE;
    }
  };

  void log_line(const std::string &text) {
    std::cout << "[PALVR-PROBE] " << text << std::endl;
  }

  std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08X", static_cast<unsigned>(hr));
    return buf;
  }

  int64_t qpc_now() {
    LARGE_INTEGER q {};
    QueryPerformanceCounter(&q);
    return q.QuadPart;
  }

  int64_t qpf_now() {
    LARGE_INTEGER q {};
    QueryPerformanceFrequency(&q);
    return q.QuadPart;
  }

  // Sleep(1) 在預設計時器（約 15.6 ms）上會被量化，90 fps 只跑得出約 63 fps。
  // 這裡用與 server 相同的高精度可等待計時器。單次最多等 1 秒，不用 INFINITE。
  struct pace_timer_t {
    HANDLE timer = nullptr;
    bool high_res = false;

    pace_timer_t() {
      timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      high_res = timer != nullptr;
      if (!timer) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
      }
    }

    ~pace_timer_t() {
      if (timer) {
        CloseHandle(timer);
      }
    }

    pace_timer_t(const pace_timer_t &) = delete;
    pace_timer_t &operator=(const pace_timer_t &) = delete;

    void sleep_qpc(int64_t ticks, int64_t qpf) const {
      if (ticks <= 0 || qpf <= 0) {
        return;
      }
      if (ticks > qpf) {
        ticks = qpf;
      }
      const int64_t units = ticks * 10000000 / qpf;
      if (units < 1) {
        return;
      }
      if (timer) {
        LARGE_INTEGER due {};
        due.QuadPart = -units;
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
          DWORD ms = static_cast<DWORD>(units / 10000 + 2);
          if (ms < 1) {
            ms = 1;
          }
          if (ms > 1100) {
            ms = 1100;
          }
          WaitForSingleObject(timer, ms);
          return;
        }
      }
      DWORD ms = static_cast<DWORD>(units / 10000);
      if (ms < 1) {
        ms = 1;
      }
      if (ms > 1000) {
        ms = 1000;
      }
      Sleep(ms);
    }

    void sleep_us(int64_t us, int64_t qpf) const {
      if (us <= 0 || qpf <= 0) {
        return;
      }
      sleep_qpc(us * qpf / 1000000, qpf);
    }
  };

  std::wstring utf8_to_wide(const std::string &text) {
    if (text.empty()) {
      return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 1) {
      return {};
    }
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
    return out;
  }

  std::string wide_to_utf8(const wchar_t *text) {
    if (!text || !text[0]) {
      return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
      return {};
    }
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
  }

  HANDLE as_handle(uint64_t value) {
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value));
  }

  void usage() {
    std::cout
      << "palvr_probe --fps N --eye N --seconds N --delay-frames N --api d3d11|d3d12\n"
      << "            --session N --adapter \"GPU name\" --fail-interop --vanish\n"
      << "--vanish: after --seconds, exit the process without BYE (simulates a game that disappears)\n"
      << "defaults: fps=90 eye=64 seconds=40 delay-frames=0 api=d3d12\n"
      << "eye is the square size of one eye and must be 34..8192\n";
  }

  bool parse_int(const char *text, int &out) {
    if (!text || !text[0]) {
      return false;
    }
    char *end = nullptr;
    const long v = std::strtol(text, &end, 10);
    if (!end || *end != '\0') {
      return false;
    }
    out = static_cast<int>(v);
    return true;
  }

  bool parse_args(int argc, char **argv, opt_t &opt) {
    for (int i = 1; i < argc; ++i) {
      const std::string a = argv[i];
      if (a == "--help" || a == "-h") {
        usage();
        return false;
      }
      if (a == "--fail-interop") {
        opt.fail_interop = true;
        continue;
      }
      if (a == "--vanish") {
        opt.vanish = true;
        continue;
      }
      if (i + 1 >= argc) {
        log_line("missing value for " + a);
        usage();
        return false;
      }
      const char *val = argv[++i];
      if (a == "--fps") {
        if (!parse_int(val, opt.fps)) {
          log_line("bad --fps");
          return false;
        }
      } else if (a == "--eye") {
        if (!parse_int(val, opt.eye)) {
          log_line("bad --eye");
          return false;
        }
      } else if (a == "--seconds") {
        if (!parse_int(val, opt.seconds)) {
          log_line("bad --seconds");
          return false;
        }
      } else if (a == "--delay-frames") {
        if (!parse_int(val, opt.delay)) {
          log_line("bad --delay-frames");
          return false;
        }
      } else if (a == "--session") {
        int session = 0;
        if (!parse_int(val, session) || session < 0) {
          log_line("bad --session");
          return false;
        }
        opt.session = static_cast<uint32_t>(session);
        opt.session_set = true;
      } else if (a == "--api") {
        const std::string api = val;
        if (api == "d3d12") {
          opt.d3d12 = true;
        } else if (api == "d3d11") {
          opt.d3d12 = false;
        } else {
          log_line("bad --api (want d3d11 or d3d12)");
          return false;
        }
      } else if (a == "--adapter") {
        opt.adapter = utf8_to_wide(val);
        if (opt.adapter.empty()) {
          log_line("bad --adapter");
          return false;
        }
      } else {
        log_line("unknown argument " + a);
        usage();
        return false;
      }
    }
    if (opt.fps < 1 || opt.fps > 1000 || opt.eye < palvr::barcode::k_grid_w || opt.eye > 8192 || opt.eye < palvr::barcode::k_grid_h || opt.seconds < 1 || opt.seconds > 3600 || opt.delay < 0 || opt.delay > 120) {
      log_line("argument out of range");
      usage();
      return false;
    }
    return true;
  }

  bool pick_adapter(const std::wstring &want, com_ptr<IDXGIAdapter1> &out, std::string &why) {
    com_ptr<IDXGIFactory1> factory;
    const HRESULT fhr = CreateDXGIFactory1(IID_PPV_ARGS(factory.put()));
    if (FAILED(fhr) || !factory) {
      why = "CreateDXGIFactory1 hr=" + hr_hex(fhr);
      return false;
    }
    struct cand_t {
      com_ptr<IDXGIAdapter1> adapter;
      std::wstring desc;
      LUID luid {};
      bool output = false;
    };
    std::vector<cand_t> cands;
    for (UINT i = 0;; ++i) {
      cand_t c;
      // §REVIEW-1215 R033：其他失敗 HRESULT 要直接結束，只有 DXGI_ERROR_NOT_FOUND 才是列舉結束，否則 c.adapter 為空會無限迴圈。
      const HRESULT ahr = factory->EnumAdapters1(i, c.adapter.put());
      if (ahr == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (FAILED(ahr)) {
        why = "EnumAdapters1 hr=" + hr_hex(ahr);
        return false;
      }
      DXGI_ADAPTER_DESC1 desc {};
      if (!c.adapter || FAILED(c.adapter->GetDesc1(&desc))) {
        continue;
      }
      if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || desc.VendorId == 0x1414u) {
        continue;
      }
      if (!want.empty() && want != desc.Description) {
        continue;
      }
      c.desc = desc.Description;
      c.luid = desc.AdapterLuid;
      com_ptr<IDXGIOutput> output;
      // §REVIEW-1215 R033：同類：EnumOutputs 的其他失敗也不該當成「有輸出」，只有 S_OK 且有物件才算。
      const HRESULT ohr = c.adapter->EnumOutputs(0, output.put());
      c.output = SUCCEEDED(ohr) && output.p != nullptr;
      cands.push_back(std::move(c));
    }
    const cand_t *choice = nullptr;
    if (cands.size() == 1) {
      choice = &cands[0];
    } else if (cands.size() > 1) {
      const cand_t *only = nullptr;
      int outs = 0;
      for (const auto &c : cands) {
        if (c.output) {
          ++outs;
          only = &c;
        }
      }
      if (outs == 1) {
        choice = only;
      } else {
        why = "ambiguous adapters; pass --adapter with the same name as the server adapter_name";
        return false;
      }
    } else if (!want.empty()) {
      why = "--adapter matched no hardware adapter";
      return false;
    } else {
      why = "no hardware adapter";
      return false;
    }
    log_line("adapter " + wide_to_utf8(choice->desc.c_str()) + " luid=" + std::to_string(choice->luid.LowPart) + ":" + std::to_string(choice->luid.HighPart));
    out.p = choice->adapter.get();
    if (out.p) {
      out.p->AddRef();
    }
    return out.p != nullptr;
  }

  void fill_sbs(uint8_t *base, int pitch, int eye, uint32_t frame_lo, uint32_t sample_id, const float rot[4]) {
    palvr::barcode::fill_eye(base, pitch, eye, eye, 0, frame_lo, sample_id, rot);
    palvr::barcode::fill_eye(base + static_cast<size_t>(eye) * 4u, pitch, eye, eye, 1, frame_lo, sample_id, rot);
  }

  bool wait_shared_fence(HANDLE evt, uint64_t (*completed)(void *), void *fence, uint64_t value, HRESULT (*arm)(void *, uint64_t, HANDLE), std::string &err) {
    const uint64_t now = completed(fence);
    if (now == UINT64_MAX) {
      err = "fence device lost";
      return false;
    }
    if (now >= value) {
      return true;
    }
    ResetEvent(evt);
    const HRESULT hr = arm(fence, value, evt);
    if (FAILED(hr)) {
      err = "SetEventOnCompletion hr=" + hr_hex(hr);
      return false;
    }
    const DWORD w = WaitForSingleObject(evt, 1000);
    const uint64_t after = completed(fence);
    if (after == UINT64_MAX) {
      err = "fence device lost";
      return false;
    }
    if (w == WAIT_OBJECT_0 || after >= value) {
      return true;
    }
    err = "own fence wait timed out";
    return false;
  }

  struct gpu_t {
    virtual ~gpu_t() = default;
    virtual bool open(const palvr_textures_t &tx, std::string &err) = 0;
    virtual bool draw(uint32_t tex_idx, uint32_t frame_lo, uint32_t sample_id, uint64_t fence_value, const float rot[4], std::string &err) = 0;
    virtual uint64_t consumed() = 0;
    virtual bool lost() = 0;
    int eye = 0;
  };

  struct gpu11_t: gpu_t {
    com_ptr<ID3D11Device> dev;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<ID3D11DeviceContext4> ctx4;
    com_ptr<ID3D11Texture2D> staging;
    com_ptr<ID3D11Texture2D> tex[PALVR_TEX_COUNT];
    com_ptr<ID3D11Fence> shared;
    com_ptr<ID3D11Fence> consumed_fence;
    com_ptr<ID3D11Fence> own;
    scoped_handle_t evt;

    bool open(const palvr_textures_t &tx, std::string &err) override {
      com_ptr<ID3D11Device1> dev1;
      com_ptr<ID3D11Device5> dev5;
      if (FAILED(dev->QueryInterface(IID_PPV_ARGS(dev1.put()))) || FAILED(dev->QueryInterface(IID_PPV_ARGS(dev5.put()))) || FAILED(ctx->QueryInterface(IID_PPV_ARGS(ctx4.put())))) {
        err = "ID3D11Device1/5 or context4 missing";
        return false;
      }
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        const HRESULT hr = dev1->OpenSharedResource1(as_handle(tx.tex_handle[i]), IID_PPV_ARGS(tex[i].put()));
        if (FAILED(hr)) {
          err = "OpenSharedResource1 texture hr=" + hr_hex(hr);
          return false;
        }
      }
      HRESULT hr = dev5->OpenSharedFence(as_handle(tx.shared_fence_handle), IID_PPV_ARGS(shared.put()));
      if (FAILED(hr)) {
        err = "OpenSharedFence shared hr=" + hr_hex(hr);
        return false;
      }
      hr = dev5->OpenSharedFence(as_handle(tx.consumed_fence_handle), IID_PPV_ARGS(consumed_fence.put()));
      if (FAILED(hr)) {
        err = "OpenSharedFence consumed hr=" + hr_hex(hr);
        return false;
      }
      hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(own.put()));
      if (FAILED(hr)) {
        err = "CreateFence hr=" + hr_hex(hr);
        return false;
      }
      D3D11_TEXTURE2D_DESC sd {};
      sd.Width = static_cast<UINT>(eye * 2);
      sd.Height = static_cast<UINT>(eye);
      sd.MipLevels = 1;
      sd.ArraySize = 1;
      sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      sd.SampleDesc.Count = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      hr = dev->CreateTexture2D(&sd, nullptr, staging.put());
      if (FAILED(hr)) {
        err = "CreateTexture2D staging hr=" + hr_hex(hr);
        return false;
      }
      evt.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (!evt) {
        err = "CreateEvent failed";
        return false;
      }
      return true;
    }

    bool draw(uint32_t tex_idx, uint32_t frame_lo, uint32_t sample_id, uint64_t fence_value, const float rot[4], std::string &err) override {
      if (tex_idx >= PALVR_TEX_COUNT || !tex[tex_idx] || !staging || !ctx4 || !shared || !own) {
        err = "d3d11 draw missing resource";
        return false;
      }
      D3D11_MAPPED_SUBRESOURCE map {};
      const HRESULT mhr = ctx->Map(staging.get(), 0, D3D11_MAP_WRITE, 0, &map);
      if (FAILED(mhr) || !map.pData) {
        err = "Map staging hr=" + hr_hex(mhr);
        return false;
      }
      fill_sbs(static_cast<uint8_t *>(map.pData), static_cast<int>(map.RowPitch), eye, frame_lo, sample_id, rot);
      ctx->Unmap(staging.get(), 0);
      ctx->CopyResource(tex[tex_idx].get(), staging.get());
      HRESULT hr = ctx4->Signal(shared.get(), fence_value);
      if (SUCCEEDED(hr)) {
        hr = ctx4->Signal(own.get(), fence_value);
      }
      ctx->Flush();
      if (FAILED(hr)) {
        err = "Signal hr=" + hr_hex(hr);
        return false;
      }
      auto completed = [](void *fence) -> uint64_t {
        return static_cast<ID3D11Fence *>(fence)->GetCompletedValue();
      };
      auto arm = [](void *fence, uint64_t value, HANDLE event) -> HRESULT {
        return static_cast<ID3D11Fence *>(fence)->SetEventOnCompletion(value, event);
      };
      return wait_shared_fence(evt.get(), completed, own.get(), fence_value, arm, err);
    }

    uint64_t consumed() override {
      return consumed_fence ? consumed_fence->GetCompletedValue() : 0;
    }

    bool lost() override {
      return !dev || dev->GetDeviceRemovedReason() != S_OK || consumed() == UINT64_MAX;
    }
  };

  struct gpu12_t: gpu_t {
    com_ptr<ID3D12Device> dev;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<ID3D12CommandAllocator> alloc;
    com_ptr<ID3D12GraphicsCommandList> list;
    com_ptr<ID3D12Resource> upload;
    com_ptr<ID3D12Resource> tex[PALVR_TEX_COUNT];
    com_ptr<ID3D12Fence> shared;
    com_ptr<ID3D12Fence> consumed_fence;
    com_ptr<ID3D12Fence> own;
    scoped_handle_t evt;
    uint8_t *mapped = nullptr;
    UINT row_pitch = 0;
    bool list_open = false;

    bool open(const palvr_textures_t &tx, std::string &err) override {
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        const HRESULT hr = dev->OpenSharedHandle(as_handle(tx.tex_handle[i]), IID_PPV_ARGS(tex[i].put()));
        if (FAILED(hr)) {
          err = "OpenSharedHandle texture hr=" + hr_hex(hr);
          return false;
        }
      }
      HRESULT hr = dev->OpenSharedHandle(as_handle(tx.shared_fence_handle), IID_PPV_ARGS(shared.put()));
      if (FAILED(hr)) {
        err = "OpenSharedHandle shared fence hr=" + hr_hex(hr);
        return false;
      }
      hr = dev->OpenSharedHandle(as_handle(tx.consumed_fence_handle), IID_PPV_ARGS(consumed_fence.put()));
      if (FAILED(hr)) {
        err = "OpenSharedHandle consumed fence hr=" + hr_hex(hr);
        return false;
      }
      hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(own.put()));
      if (FAILED(hr)) {
        err = "CreateFence hr=" + hr_hex(hr);
        return false;
      }
      const UINT raw = static_cast<UINT>(eye * 2 * 4);
      row_pitch = (raw + 255u) & ~255u;
      D3D12_HEAP_PROPERTIES heap {};
      heap.Type = D3D12_HEAP_TYPE_UPLOAD;
      D3D12_RESOURCE_DESC bd {};
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = static_cast<UINT64>(row_pitch) * static_cast<UINT64>(eye);
      bd.Height = 1;
      bd.DepthOrArraySize = 1;
      bd.MipLevels = 1;
      bd.Format = DXGI_FORMAT_UNKNOWN;
      bd.SampleDesc.Count = 1;
      bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.put()));
      if (FAILED(hr)) {
        err = "CreateCommittedResource upload hr=" + hr_hex(hr);
        return false;
      }
      const D3D12_RANGE no_read {0, 0};
      hr = upload->Map(0, &no_read, reinterpret_cast<void **>(&mapped));
      if (FAILED(hr) || !mapped) {
        err = "Map upload hr=" + hr_hex(hr);
        return false;
      }
      evt.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (!evt) {
        err = "CreateEvent failed";
        return false;
      }
      return true;
    }

    bool draw(uint32_t tex_idx, uint32_t frame_lo, uint32_t sample_id, uint64_t fence_value, const float rot[4], std::string &err) override {
      if (tex_idx >= PALVR_TEX_COUNT || !tex[tex_idx] || !list || !queue || !mapped) {
        err = "d3d12 draw missing resource";
        return false;
      }
      if (!list_open) {
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.get(), nullptr))) {
          err = "command list reset failed";
          return false;
        }
        list_open = true;
      }
      std::memset(mapped, 0, static_cast<size_t>(row_pitch) * static_cast<size_t>(eye));
      fill_sbs(mapped, static_cast<int>(row_pitch), eye, frame_lo, sample_id, rot);

      D3D12_RESOURCE_BARRIER to_copy {};
      to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      to_copy.Transition.pResource = tex[tex_idx].get();
      to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
      to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      list->ResourceBarrier(1, &to_copy);

      D3D12_TEXTURE_COPY_LOCATION dst {};
      dst.pResource = tex[tex_idx].get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = 0;
      D3D12_TEXTURE_COPY_LOCATION src {};
      src.pResource = upload.get();
      src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint.Offset = 0;
      src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      src.PlacedFootprint.Footprint.Width = static_cast<UINT>(eye * 2);
      src.PlacedFootprint.Footprint.Height = static_cast<UINT>(eye);
      src.PlacedFootprint.Footprint.Depth = 1;
      src.PlacedFootprint.Footprint.RowPitch = row_pitch;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

      D3D12_RESOURCE_BARRIER to_common = to_copy;
      to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      to_common.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
      list->ResourceBarrier(1, &to_common);
      if (FAILED(list->Close())) {
        list_open = false;
        err = "command list close failed";
        return false;
      }
      list_open = false;
      ID3D12CommandList *lists[] = {list.get()};
      queue->ExecuteCommandLists(1, lists);
      HRESULT hr = queue->Signal(shared.get(), fence_value);
      if (SUCCEEDED(hr)) {
        hr = queue->Signal(own.get(), fence_value);
      }
      if (FAILED(hr)) {
        err = "queue Signal hr=" + hr_hex(hr);
        return false;
      }
      auto completed = [](void *fence) -> uint64_t {
        return static_cast<ID3D12Fence *>(fence)->GetCompletedValue();
      };
      auto arm = [](void *fence, uint64_t value, HANDLE event) -> HRESULT {
        return static_cast<ID3D12Fence *>(fence)->SetEventOnCompletion(value, event);
      };
      return wait_shared_fence(evt.get(), completed, own.get(), fence_value, arm, err);
    }

    uint64_t consumed() override {
      return consumed_fence ? consumed_fence->GetCompletedValue() : 0;
    }

    bool lost() override {
      if (!dev) {
        return true;
      }
      const HRESULT hr = dev->GetDeviceRemovedReason();
      return hr != S_OK || consumed() == UINT64_MAX;
    }
  };

  bool make_gpu(const opt_t &opt, IDXGIAdapter1 *adapter, std::unique_ptr<gpu_t> &out, std::string &err) {
    if (opt.d3d12) {
      auto gpu = std::make_unique<gpu12_t>();
      gpu->eye = opt.eye;
      HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(gpu->dev.put()));
      if (FAILED(hr)) {
        hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(gpu->dev.put()));
      }
      if (FAILED(hr) || !gpu->dev) {
        err = "D3D12CreateDevice hr=" + hr_hex(hr);
        return false;
      }
      D3D12_COMMAND_QUEUE_DESC qd {};
      qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
      hr = gpu->dev->CreateCommandQueue(&qd, IID_PPV_ARGS(gpu->queue.put()));
      if (FAILED(hr)) {
        err = "CreateCommandQueue hr=" + hr_hex(hr);
        return false;
      }
      hr = gpu->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(gpu->alloc.put()));
      if (FAILED(hr)) {
        err = "CreateCommandAllocator hr=" + hr_hex(hr);
        return false;
      }
      hr = gpu->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu->alloc.get(), nullptr, IID_PPV_ARGS(gpu->list.put()));
      if (FAILED(hr)) {
        err = "CreateCommandList hr=" + hr_hex(hr);
        return false;
      }
      if (FAILED(gpu->list->Close())) {
        err = "initial command list close failed";
        return false;
      }
      out = std::move(gpu);
      return true;
    }
    auto gpu = std::make_unique<gpu11_t>();
    gpu->eye = opt.eye;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, gpu->dev.put(), nullptr, gpu->ctx.put());
    if (FAILED(hr) || !gpu->dev || !gpu->ctx) {
      err = "D3D11CreateDevice hr=" + hr_hex(hr);
      return false;
    }
    out = std::move(gpu);
    return true;
  }

  struct snap_t {
    uint32_t sample_id = 0;
    uint32_t space_epoch = 0;
    int64_t applied_ticks = 0;
    float pos[3] {};
    float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
    float fov[2][4] {};
    float ipd = 0.0f;
    bool valid = false;
  };

  snap_t read_pose(palvr_shm_t *shm) {
    snap_t snap;
    if (!shm) {
      return snap;
    }
    const uint64_t wi = palvr_load_acquire_u64(&shm->poses.write_index);
    if (wi == 0) {
      return snap;
    }
    const uint32_t index = static_cast<uint32_t>((wi - 1) % PALVR_POSE_SLOTS);
    palvr_pose_slot_t slot {};
    if (!palvr_seq_read(&shm->poses.slot[index].seq, &slot, &shm->poses.slot[index], sizeof slot) || slot.sample_id == 0) {
      return snap;
    }
    snap.sample_id = slot.sample_id;
    snap.space_epoch = slot.space_epoch;
    snap.applied_ticks = qpc_now();
    std::memcpy(snap.pos, slot.head_pos, sizeof snap.pos);
    std::memcpy(snap.rot, slot.head_rot, sizeof snap.rot);
    std::memcpy(snap.fov, slot.fov_tan, sizeof snap.fov);
    snap.ipd = slot.ipd_m;
    snap.valid = (slot.flags & PALVR_POSE_F_VALID) != 0;
    return snap;
  }

  void publish_frame(palvr_shm_t *shm, HANDLE evt_frame, const palvr_frame_desc_t &desc) {
    auto *slot = &shm->frames.slot[desc.frame_seq % PALVR_FRAME_SLOTS];
    const uint64_t cur = palvr_load_acquire_u64(&slot->seq);
    const uint64_t odd = (cur & 1ull) ? cur : cur + 1ull;
    palvr_seq_write_begin(&slot->seq, odd);
    std::memcpy(reinterpret_cast<char *>(slot) + sizeof(uint64_t), reinterpret_cast<const char *>(&desc) + sizeof(uint64_t), sizeof(desc) - sizeof(uint64_t));
    palvr_store_release_u64(&slot->seq, odd + 1ull);
    palvr_store_release_u64(&shm->frames.write_index, desc.frame_seq);
    shm->writer.frames_published = desc.frame_seq;
    shm->writer.last_applied_sample_id = desc.sample_id;
    shm->writer.last_present_ticks = desc.present_ticks;
    if (evt_frame) {
      SetEvent(evt_frame);
    }
  }

  bool write_all(HANDLE pipe, const void *data, DWORD n) {
    DWORD wrote = 0;
    return WriteFile(pipe, data, n, &wrote, nullptr) && wrote == n;
  }

  bool read_msg(HANDLE pipe, std::vector<uint8_t> &buf, DWORD &n) {
    n = 0;
    return ReadFile(pipe, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n >= sizeof(palvr_msg_hdr_t);
  }

  void fill_hdr(palvr_msg_hdr_t &hdr, uint16_t type, uint32_t size, uint32_t seq) {
    hdr.magic = PALVR_MAGIC_PIPE;
    hdr.type = type;
    hdr.flags = 0;
    hdr.size = size;
    hdr.seq = seq;
  }

  bool send_bye(HANDLE pipe, uint32_t reason, uint32_t seq) {
    palvr_bye_t bye {};
    fill_hdr(bye.hdr, PALVR_MSG_BYE, sizeof bye, seq);
    bye.reason = reason;
    return write_all(pipe, &bye, sizeof bye);
  }

}  // namespace

int main(int argc, char **argv) {
  opt_t opt;
  if (argc <= 1) {
    // 沒有參數就用預設，方便直接雙擊或只打檔名。
  }
  if (!parse_args(argc, argv, opt)) {
    return k_exit_handshake;
  }
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(co) && co != RPC_E_CHANGED_MODE) {
    log_line("CoInitializeEx hr=" + hr_hex(co));
  }

  const DWORD session = opt.session_set ? opt.session : WTSGetActiveConsoleSessionId();
  if (session == 0xFFFFFFFFu) {
    log_line("no active console session");
    return k_exit_handshake;
  }

  std::string why;
  com_ptr<IDXGIAdapter1> adapter;
  if (!pick_adapter(opt.adapter, adapter, why)) {
    log_line(why);
    return k_exit_handshake;
  }
  DXGI_ADAPTER_DESC1 adesc {};
  adapter->GetDesc1(&adesc);

  const std::wstring pipe_name = std::wstring(L"\\\\.\\pipe\\VipleStreamPALVR-") + std::to_wstring(session);
  scoped_handle_t pipe;
  const DWORD t0 = GetTickCount();
  for (;;) {
    pipe.reset(CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
    if (pipe) {
      break;
    }
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) {
      log_line("pipe not found for console session " + std::to_string(session) + ". The installed SYSTEM service is probably not running.");
      return k_exit_handshake;
    }
    if (e != ERROR_PIPE_BUSY || GetTickCount() - t0 > 2000) {
      log_line("CreateFile pipe failed err=" + std::to_string(e) + ". Run this as the logged-on console user.");
      return k_exit_handshake;
    }
    WaitNamedPipeW(pipe_name.c_str(), 200);
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) {
    log_line("SetNamedPipeHandleState err=" + std::to_string(GetLastError()));
    return k_exit_handshake;
  }
  log_line("connected session=" + std::to_string(session) + " api=" + (opt.d3d12 ? std::string("d3d12") : std::string("d3d11")) + " eye=" + std::to_string(opt.eye) + " fps=" + std::to_string(opt.fps));

  uint32_t out_seq = 1;
  palvr_hello_t hello {};
  fill_hdr(hello.hdr, PALVR_MSG_HELLO, sizeof hello, out_seq);
  hello.abi_version = PALVR_ABI_VERSION;
  hello.pid = GetCurrentProcessId();
  hello.eye_w = static_cast<uint32_t>(opt.eye);
  hello.eye_h = static_cast<uint32_t>(opt.eye);
  hello.dxgi_format = PALVR_DXGI_FORMAT_B8G8R8A8_UNORM;
  hello.adapter_luid_low = adesc.AdapterLuid.LowPart;
  hello.adapter_luid_high = adesc.AdapterLuid.HighPart;
  if (!write_all(pipe.get(), &hello, sizeof hello)) {
    log_line("hello write failed err=" + std::to_string(GetLastError()));
    return k_exit_handshake;
  }

  std::vector<uint8_t> buf(PALVR_PIPE_MAX_MSG);
  DWORD n = 0;
  if (!read_msg(pipe.get(), buf, n)) {
    log_line("hello reply failed err=" + std::to_string(GetLastError()));
    return k_exit_handshake;
  }
  palvr_msg_hdr_t hdr {};
  std::memcpy(&hdr, buf.data(), sizeof hdr);
  if (hdr.magic != PALVR_MAGIC_PIPE || hdr.size != n) {
    log_line("bad reply");
    return k_exit_handshake;
  }
  if (hdr.type == PALVR_MSG_REJECT) {
    palvr_reject_t rej {};
    if (n >= sizeof rej) {
      std::memcpy(&rej, buf.data(), sizeof rej);
    }
    log_line("rejected reason=" + std::to_string(rej.reason) + " detail=" + std::to_string(rej.detail));
    return k_exit_handshake;
  }
  if (hdr.type != PALVR_MSG_WELCOME || n != sizeof(palvr_welcome_t)) {
    log_line("expected WELCOME");
    return k_exit_handshake;
  }
  palvr_welcome_t welcome {};
  std::memcpy(&welcome, buf.data(), sizeof welcome);

  if (!read_msg(pipe.get(), buf, n)) {
    log_line("textures read failed err=" + std::to_string(GetLastError()));
    return k_exit_handshake;
  }
  std::memcpy(&hdr, buf.data(), sizeof hdr);
  if (hdr.type == PALVR_MSG_BYE) {
    palvr_bye_t bye {};
    if (n >= sizeof bye) {
      std::memcpy(&bye, buf.data(), sizeof bye);
    }
    log_line("server bye reason=" + std::to_string(bye.reason) + " before textures");
    return k_exit_handshake;
  }
  if (hdr.magic != PALVR_MAGIC_PIPE || hdr.type != PALVR_MSG_TEXTURES || n != sizeof(palvr_textures_t)) {
    log_line("expected TEXTURES");
    return k_exit_handshake;
  }
  palvr_textures_t textures {};
  std::memcpy(&textures, buf.data(), sizeof textures);
  if (textures.generation != welcome.generation || textures.width != hello.eye_w * 2 || textures.height != hello.eye_h || textures.dxgi_format != PALVR_DXGI_FORMAT_B8G8R8A8_UNORM || textures.tex_count != PALVR_TEX_COUNT) {
    log_line("texture description does not match hello");
    send_bye(pipe.get(), PALVR_BYE_PROTOCOL_ERROR, ++out_seq);
    return k_exit_handshake;
  }

  std::unique_ptr<gpu_t> gpu;
  if (!make_gpu(opt, adapter.get(), gpu, why)) {
    log_line(why);
    return k_exit_interop;
  }
  if (!gpu->open(textures, why)) {
    log_line(why);
    send_bye(pipe.get(), PALVR_BYE_DEVICE_LOST, ++out_seq);
    return k_exit_interop;
  }
  if (opt.fail_interop) {
    log_line("fail-interop: opened shared resources, sending BYE DEVICE_LOST");
    send_bye(pipe.get(), PALVR_BYE_DEVICE_LOST, ++out_seq);
    return k_exit_interop;
  }

  scoped_handle_t shm_handle {as_handle(welcome.shm_handle)};
  scoped_handle_t evt_pose {as_handle(welcome.evt_pose_handle)};
  scoped_handle_t evt_frame {as_handle(welcome.evt_frame_handle)};
  void *view = MapViewOfFile(shm_handle.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, welcome.section_size);
  if (!view) {
    log_line("MapViewOfFile err=" + std::to_string(GetLastError()));
    send_bye(pipe.get(), PALVR_BYE_PROTOCOL_ERROR, ++out_seq);
    return k_exit_handshake;
  }
  auto *shm = static_cast<palvr_shm_t *>(view);
  shm->writer.writer_pid = GetCurrentProcessId();
  palvr_store_release_u64(&shm->writer.heartbeat_ticks, static_cast<uint64_t>(qpc_now()));

  ++out_seq;
  palvr_ready_t ready {};
  fill_hdr(ready.hdr, PALVR_MSG_READY, sizeof ready, out_seq);
  ready.generation = welcome.generation;
  if (!write_all(pipe.get(), &ready, sizeof ready)) {
    log_line("READY write failed");
    UnmapViewOfFile(view);
    return k_exit_handshake;
  }
  log_line("ready gen=" + std::to_string(welcome.generation));

  const int64_t qpf = qpf_now();
  const int64_t period = qpf > 0 ? qpf / opt.fps : 0;
  const int64_t start = qpc_now();
  const int64_t end = start + static_cast<int64_t>(opt.seconds) * (qpf > 0 ? qpf : 1);
  uint64_t frame_seq = 0;
  uint64_t tex_fence[PALVR_TEX_COUNT] = {};
  std::deque<snap_t> history;
  bool slot_logged = false;
  bool lag_logged = false;
  int rc = k_exit_ok;
  pace_timer_t pace;
  log_line(pace.high_res ? "pace timer=high-resolution" : (pace.timer ? "pace timer=coarse" : "pace timer=sleep"));
  int64_t fps_window_start = start;
  uint64_t fps_window_frames = 0;

  while (qpc_now() < end) {
    palvr_store_release_u64(&shm->writer.heartbeat_ticks, static_cast<uint64_t>(qpc_now()));
    if (gpu->lost()) {
      log_line("device lost");
      send_bye(pipe.get(), PALVR_BYE_DEVICE_LOST, ++out_seq);
      rc = k_exit_interop;
      break;
    }
    const uint64_t next_seq = frame_seq + 1;
    const uint32_t tex_idx = static_cast<uint32_t>((next_seq - 1) % PALVR_TEX_COUNT);
    const uint64_t done = gpu->consumed();
    if (done == UINT64_MAX) {
      log_line("consumed fence device lost");
      send_bye(pipe.get(), PALVR_BYE_DEVICE_LOST, ++out_seq);
      rc = k_exit_interop;
      break;
    }
    // 一次只放一幀在外面。server 的 latest-wins 才不會把還沒讀的幀算成 lost，3000 幀的 pass 才站得住。
    // 等 slot 時用約 200 µs 的高精度睡眠，不用 Sleep(1)（那個會被 15.6 ms 的系統時鐘量化）。
    if (frame_seq != 0 && done < frame_seq) {
      if (!slot_logged) {
        slot_logged = true;
        log_line("waiting for the server to consume the previous frame. Set vr_dev_palvr_barcode, or connect a direct-submit stream.");
      }
      pace.sleep_us(200, qpf);
      continue;
    }
    const int64_t now = qpc_now();
    const int64_t due = start + static_cast<int64_t>(frame_seq) * period;
    if (period > 0 && now < due) {
      const int64_t left = due - now;
      const int64_t units = qpf > 0 ? left * 10000000 / qpf : 0;
      if (units >= 1) {
        pace.sleep_qpc(left, qpf);
        continue;
      }
    }

    history.push_back(read_pose(shm));
    while (static_cast<int>(history.size()) > opt.delay + 1) {
      history.pop_front();
    }
    snap_t applied;
    if (static_cast<int>(history.size()) == opt.delay + 1) {
      applied = history.front();
    }

    if (opt.delay > 0 && applied.sample_id != 0 && !history.empty()) {
      const uint32_t latest_id = history.back().sample_id;
      if (latest_id > applied.sample_id && (!lag_logged || (next_seq % 300ull) == 0)) {
        lag_logged = true;
        char lag[96];
        std::snprintf(lag, sizeof lag, "pose applied=%u latest=%u", applied.sample_id, latest_id);
        log_line(lag);
      }
    }

    if (!gpu->draw(tex_idx, static_cast<uint32_t>(next_seq), applied.sample_id, next_seq, applied.rot, why)) {
      log_line(why);
      send_bye(pipe.get(), PALVR_BYE_DEVICE_LOST, ++out_seq);
      rc = k_exit_interop;
      break;
    }
    const int64_t done_qpc = qpc_now();
    palvr_frame_desc_t desc {};
    desc.frame_seq = next_seq;
    desc.generation = welcome.generation;
    desc.fence_value = next_seq;
    desc.tex_idx = tex_idx;
    // 還沒套到 sample_id != 0 的姿態：明確標 POSE_NONE，位置與四元數留 0。
    // snap 的預設四元數是單位元，不能抄進去，否則 server 會把它當可重投影的姿態。
    // 有編號但這一筆無效，才是 POSE_FALLBACK。
    const bool have_pose = applied.valid && applied.sample_id != 0;
    if (have_pose) {
      desc.flags = PALVR_FRM_POSE_VALID;
      desc.sample_id = applied.sample_id;
      desc.space_epoch = applied.space_epoch;
      std::memcpy(desc.render_pos, applied.pos, sizeof desc.render_pos);
      std::memcpy(desc.render_rot, applied.rot, sizeof desc.render_rot);
      std::memcpy(desc.fov_tan, applied.fov, sizeof desc.fov_tan);
      desc.ipd_m = applied.ipd;
      desc.pose_applied_ticks = applied.applied_ticks;
    } else if (applied.sample_id != 0) {
      desc.flags = PALVR_FRM_POSE_FALLBACK;
      desc.sample_id = applied.sample_id;
      desc.space_epoch = applied.space_epoch;
      std::memcpy(desc.render_pos, applied.pos, sizeof desc.render_pos);
      std::memcpy(desc.render_rot, applied.rot, sizeof desc.render_rot);
      std::memcpy(desc.fov_tan, applied.fov, sizeof desc.fov_tan);
      desc.ipd_m = applied.ipd;
      desc.pose_applied_ticks = applied.applied_ticks;
    } else {
      desc.flags = PALVR_FRM_POSE_NONE;
    }
    desc.eye_w = hello.eye_w;
    desc.eye_h = hello.eye_h;
    desc.present_ticks = done_qpc;
    desc.gpu_done_ticks = done_qpc;
    publish_frame(shm, evt_frame.get(), desc);
    frame_seq = next_seq;
    ++fps_window_frames;
    if (qpf > 0) {
      const int64_t fps_now = qpc_now();
      if (fps_now - fps_window_start >= qpf) {
        const double sec = static_cast<double>(fps_now - fps_window_start) / static_cast<double>(qpf);
        const double measured = sec > 0.0 ? static_cast<double>(fps_window_frames) / sec : 0.0;
        char fps_buf[96];
        std::snprintf(fps_buf, sizeof fps_buf, "fps=%.1f frames=%llu", measured, static_cast<unsigned long long>(fps_window_frames));
        log_line(fps_buf);
        fps_window_start = fps_now;
        fps_window_frames = 0;
      }
    }
    if (frame_seq == 1 || (frame_seq % 1000ull) == 0) {
      log_line("published frames=" + std::to_string(frame_seq));
    }
  }

  if (rc == k_exit_ok && opt.vanish) {
    // 不送 BYE、不關 handle：管線由系統在行程結束時斷掉，server 只看得到讀取失敗。
    log_line("vanish frames=" + std::to_string(frame_seq) + " (exiting without BYE)");
    std::cout.flush();
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(k_exit_ok));
  }
  if (rc == k_exit_ok) {
    send_bye(pipe.get(), PALVR_BYE_NORMAL, ++out_seq);
    log_line("done frames=" + std::to_string(frame_seq) + " api=" + (opt.d3d12 ? std::string("d3d12") : std::string("d3d11")) + " seconds=" + std::to_string(opt.seconds) + " delay=" + std::to_string(opt.delay));
  }
  UnmapViewOfFile(view);
  if (SUCCEEDED(co)) {
    CoUninitialize();
  }
  return rc;
}
