// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marcelo Guibout
// 本檔的跨卡共享 heap／fence、暫存環與「只處理最新一格」排程移植自
// neural-coprocessor 的 src/gpu0_stage.cpp、src/gpu1_context.cpp、
// src/dx11_producer.cpp（MIT License，Copyright (c) 2026 Marcelo Guibout）。
// 修改：只保留本探測需要的最短路徑；移除 mgpu.ini、ReShade、NGX、diag 與
// 多螢幕 tiebreak；標頭縮成 64 B；加入 copy queue timestamp 與 QPC 量測。
/**
 * @file video_path.cpp
 * @brief 強卡來源、暫存環、cross-adapter 搬移與弱卡接收的實作。
 */
#include "video_path.h"

#include <cstdio>
#include <cstdlib>

namespace probe {

  namespace {
    constexpr uint32_t align_up(uint32_t v, uint32_t a) {
      return (v + a - 1) / a * a;
    }

    const char *kShaderSource = R"(
cbuffer Params : register(b0)
{
  uint frame;
  uint width;
  uint height;
  uint pad;
};

struct VSOut
{
  float4 pos : SV_Position;
};

VSOut main_vs(uint id : SV_VertexID)
{
  VSOut o;
  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
  o.pos = float4(p, 0.0, 1.0);
  return o;
}

// 每幀不同的內容：移動條紋 + 幀號調色；左上角 32x3 逐位元畫出幀號（0..31 bit）。
float4 main_ps(float4 pos : SV_Position) : SV_Target
{
  uint x = (uint)pos.x;
  uint y = (uint)pos.y;
  if (y < 3u && x < 32u)
  {
    float v = ((frame >> x) & 1u) ? 1.0 : 0.0;
    return float4(v, v, v, 1.0);
  }
  float fx = (float)((x + frame * 7u) % 256u) / 255.0;
  float fy = (float)((y + frame * 3u) % 256u) / 255.0;
  float band = (float)(((x + y + frame * 11u) >> 4) & 1u);
  return float4(fx * 0.6 + band * 0.4, fy * 0.6 + (1.0 - band) * 0.4, (float)(frame & 255u) / 255.0, 1.0);
}

// NV12 的 UV 平面：每幀換一個色度，避免整段內容只有 luma 在動。
float4 main_ps_uv(float4 pos : SV_Position) : SV_Target
{
  float u = 0.25 + 0.5 * (float)((frame * 5u) & 63u) / 63.0;
  return float4(u, 0.5, 0.0, 1.0);
}
)";

    com_ptr<ID3DBlob> compile_shader(const char *entry, const char *target) {
      com_ptr<ID3DBlob> code;
      com_ptr<ID3DBlob> err;
      HRESULT hr = D3DCompile(kShaderSource, std::strlen(kShaderSource), "enc_offload_probe.hlsl",
                              nullptr, nullptr, entry, target, 0, 0, code.put(), err.put());
      if (FAILED(hr)) {
        std::string msg = err ? std::string(static_cast<const char *>(err->GetBufferPointer()), err->GetBufferSize()) : std::string();
        throw probe_error(std::string("D3DCompile(") + entry + ") failed, hr=" + hr_hex(hr) + " " + msg, hr);
      }
      return code;
    }

    com_ptr<ID3D12Resource> make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state) {
      D3D12_HEAP_PROPERTIES hp {};
      hp.Type = type;
      D3D12_RESOURCE_DESC bd {};
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = bytes;
      bd.Height = 1;
      bd.DepthOrArraySize = 1;
      bd.MipLevels = 1;
      bd.Format = DXGI_FORMAT_UNKNOWN;
      bd.SampleDesc.Count = 1;
      bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      com_ptr<ID3D12Resource> res;
      throw_if_failed(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr,
                                                   IID_PPV_ARGS(res.put())),
                      "CreateCommittedResource(buffer)");
      return res;
    }
  }

  gpu_device create_gpu_device(IDXGIAdapter1 *adapter, const char *role) {
    gpu_device g;
    DXGI_ADAPTER_DESC1 desc {};
    throw_if_failed(adapter->GetDesc1(&desc), "IDXGIAdapter1::GetDesc1");
    g.name = narrow(desc.Description);
    g.vendor_id = desc.VendorId;
    g.dedicated_vram_mb = desc.DedicatedVideoMemory / (1024ull * 1024ull);

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got {};
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, fl, 1,
                                   D3D11_SDK_VERSION, g.d3d11.put(), &got, g.ctx.put());
    if (FAILED(hr)) {
      throw probe_error(std::string("D3D11CreateDevice(") + role + ") failed, hr=" + hr_hex(hr), hr);
    }

    hr = g.d3d11->QueryInterface(IID_PPV_ARGS(g.dev5.put()));
    if (FAILED(hr)) {
      throw probe_error(std::string("ID3D11Device5(") + role + ") unavailable, hr=" + hr_hex(hr), hr);
    }
    hr = g.ctx->QueryInterface(IID_PPV_ARGS(g.ctx4.put()));
    if (FAILED(hr)) {
      throw probe_error(std::string("ID3D11DeviceContext4(") + role + ") unavailable, hr=" + hr_hex(hr), hr);
    }

    hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(g.d3d12.put()));
    if (FAILED(hr)) {
      throw probe_error(std::string("D3D12CreateDevice(") + role + ") failed, hr=" + hr_hex(hr), hr);
    }

    return g;
  }

  void source_gen::init(gpu_device &gpu, int width, int height, bool nv12) {
    width_ = width;
    height_ = height;
    nv12_ = nv12;
    ctx_ = gpu.ctx.get();

    D3D11_TEXTURE2D_DESC td {};
    td.Width = static_cast<UINT>(width);
    td.Height = static_cast<UINT>(height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    throw_if_failed(gpu.d3d11->CreateTexture2D(&td, nullptr, tex_.put()), "CreateTexture2D(source)");

    if (nv12) {
      D3D11_RENDER_TARGET_VIEW_DESC rd {};
      rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      rd.Format = DXGI_FORMAT_R8_UNORM;
      throw_if_failed(gpu.d3d11->CreateRenderTargetView(tex_.get(), &rd, rtv_y_.put()), "CreateRenderTargetView(NV12 Y)");
      rd.Format = DXGI_FORMAT_R8G8_UNORM;
      throw_if_failed(gpu.d3d11->CreateRenderTargetView(tex_.get(), &rd, rtv_uv_.put()), "CreateRenderTargetView(NV12 UV)");
    }
    else {
      throw_if_failed(gpu.d3d11->CreateRenderTargetView(tex_.get(), nullptr, rtv_y_.put()), "CreateRenderTargetView(BGRA)");
    }

    auto vsb = compile_shader("main_vs", "vs_5_0");
    throw_if_failed(gpu.d3d11->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, vs_.put()),
                    "CreateVertexShader");
    auto psb = compile_shader("main_ps", "ps_5_0");
    throw_if_failed(gpu.d3d11->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, ps_main_.put()),
                    "CreatePixelShader");
    if (nv12) {
      auto psub = compile_shader("main_ps_uv", "ps_5_0");
      throw_if_failed(gpu.d3d11->CreatePixelShader(psub->GetBufferPointer(), psub->GetBufferSize(), nullptr, ps_uv_.put()),
                      "CreatePixelShader(uv)");
    }

    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    throw_if_failed(gpu.d3d11->CreateBuffer(&bd, nullptr, cb_.put()), "CreateBuffer(constants)");

    // 全螢幕三角形不做剔除
    D3D11_RASTERIZER_DESC rs {};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    com_ptr<ID3D11RasterizerState> rstate;
    throw_if_failed(gpu.d3d11->CreateRasterizerState(&rs, rstate.put()), "CreateRasterizerState");
    ctx_->RSSetState(rstate.get());

    if (nv12) {
      const float y_black[] = {0.0f, 0.0f, 0.0f, 0.0f};
      const float uv_neutral[] = {0.5f, 0.5f, 0.5f, 0.5f};
      ctx_->ClearRenderTargetView(rtv_y_.get(), y_black);
      ctx_->ClearRenderTargetView(rtv_uv_.get(), uv_neutral);
    }
  }

  void source_gen::render(uint64_t frame) {
    D3D11_MAPPED_SUBRESOURCE m {};
    throw_if_failed(ctx_->Map(cb_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "Map(constants)");
    uint32_t params[4] = {static_cast<uint32_t>(frame), static_cast<uint32_t>(width_),
                          static_cast<uint32_t>(height_), 0};
    std::memcpy(m.pData, params, sizeof(params));
    ctx_->Unmap(cb_.get(), 0);

    D3D11_VIEWPORT vp {};
    vp.Width = static_cast<float>(width_);
    vp.Height = static_cast<float>(height_);
    vp.MaxDepth = 1.0f;
    ctx_->RSSetViewports(1, &vp);

    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_.get(), nullptr, 0);
    auto cb = cb_.get();
    ctx_->PSSetConstantBuffers(0, 1, &cb);

    auto draw = [&](ID3D11PixelShader *ps, ID3D11RenderTargetView *rtv) {
      ctx_->PSSetShader(ps, nullptr, 0);
      ctx_->OMSetRenderTargets(1, &rtv, nullptr);
      ctx_->Draw(3, 0);
    };

    draw(ps_main_.get(), rtv_y_.get());
    if (nv12_) {
      draw(ps_uv_.get(), rtv_uv_.get());
    }
  }

  // ---------------------------------------------------------------- offload_path

  void offload_path::fence_watcher::start(ID3D12Fence *fence, uint32_t total, uint64_t t0_qpc) {
    ms.assign(total, 0.0);
    ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) {
      throw probe_error("CreateEventW(fence watcher) failed", HRESULT_FROM_WIN32(GetLastError()));
    }
    stop.store(false);
    completed.store(0);
    th = std::thread([this, fence, total, t0_qpc] {
      for (uint32_t seq = 1; seq <= total; ++seq) {
        if (stop.load(std::memory_order_relaxed)) {
          break;
        }
        if (FAILED(fence->SetEventOnCompletion(seq, ev))) {
          break;
        }
        const DWORD w = WaitForSingleObject(ev, 500);
        if (w != WAIT_OBJECT_0) {
          if (stop.load(std::memory_order_relaxed)) {
            break;
          }
          --seq;  // 逾時：同一個序號再等一次
          continue;
        }
        if (stop.load(std::memory_order_relaxed)) {
          break;
        }
        ms[seq - 1] = qpc_ms(qpc_now() - t0_qpc);
        completed.store(seq, std::memory_order_release);
      }
    });
  }

  void offload_path::fence_watcher::stop_join() {
    stop.store(true);
    if (ev) {
      SetEvent(ev);
    }
    if (th.joinable()) {
      th.join();
    }
    if (ev) {
      CloseHandle(ev);
      ev = nullptr;
    }
  }

  void offload_path::wait_fence(ID3D12Fence *fence, uint64_t value, const char *what) {
    if (fence->GetCompletedValue() >= value) {
      return;
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) {
      throw probe_error(std::string("CreateEventW(") + what + ") failed", HRESULT_FROM_WIN32(GetLastError()));
    }
    throw_if_failed(fence->SetEventOnCompletion(value, ev), "SetEventOnCompletion");
    const DWORD w = WaitForSingleObject(ev, 10000);
    CloseHandle(ev);
    if (w != WAIT_OBJECT_0) {
      throw probe_error(std::string("timeout waiting for ") + what, E_FAIL);
    }
  }

  void offload_path::init(gpu_device &strong, gpu_device &weak, const setup &s) {
    cfg_ = s;
    strong_ = &strong;
    weak_ = &weak;

    row_pitch_ = align_up(cfg_.nv12 ? static_cast<uint32_t>(cfg_.width) : static_cast<uint32_t>(cfg_.width) * 4u, 256u);
    const uint64_t plane = static_cast<uint64_t>(row_pitch_) * static_cast<uint64_t>(cfg_.height);
    payload_bytes_ = static_cast<uint32_t>(plane + (cfg_.nv12 ? plane / 2 : 0));
    slot_stride_ = align_up(kSlotHeaderArea + payload_bytes_, 65536u);
    heap_bytes_ = static_cast<uint64_t>(slot_stride_) * static_cast<uint64_t>(cfg_.ring);

    const DXGI_FORMAT fmt = cfg_.nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;

    // ---- 共享 heap：開在強卡，handle 開在 heap 上（不是 placed resource）----
    {
      D3D12_HEAP_PROPERTIES hp {};
      hp.Type = D3D12_HEAP_TYPE_DEFAULT;
      hp.CreationNodeMask = 1;
      hp.VisibleNodeMask = 1;
      D3D12_HEAP_DESC hd {};
      hd.SizeInBytes = heap_bytes_;
      hd.Properties = hp;
      hd.Alignment = 65536;
      hd.Flags = static_cast<D3D12_HEAP_FLAGS>(D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER);
      throw_if_failed(strong.d3d12->CreateHeap(&hd, IID_PPV_ARGS(heap_.put())), "CreateHeap(cross-adapter)");
      throw_if_failed(strong.d3d12->CreateSharedHandle(heap_.get(), nullptr, GENERIC_ALL, nullptr, &heap_share_),
                      "CreateSharedHandle(heap)");
      throw_if_failed(weak.d3d12->OpenSharedHandle(heap_share_, IID_PPV_ARGS(heap_weak_.put())),
                      "OpenSharedHandle(heap, weak)");
    }

    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = heap_bytes_;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    throw_if_failed(strong.d3d12->CreatePlacedResource(heap_.get(), 0, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(heap_res_strong_.put())),
                    "CreatePlacedResource(strong)");
    throw_if_failed(weak.d3d12->CreatePlacedResource(heap_weak_.get(), 0, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(heap_res_weak_.put())),
                    "CreatePlacedResource(weak)");

    // ---- 強卡暫存環：D3D11 材質（NT handle）→ D3D12 讀 ----
    const UINT ring = static_cast<UINT>(cfg_.ring);
    stage11_.resize(ring);
    stage12_.resize(ring);
    for (UINT i = 0; i < ring; ++i) {
      D3D11_TEXTURE2D_DESC td {};
      td.Width = static_cast<UINT>(cfg_.width);
      td.Height = static_cast<UINT>(cfg_.height);
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = fmt;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
      throw_if_failed(strong.d3d11->CreateTexture2D(&td, nullptr, stage11_[i].put()), "CreateTexture2D(stage)");

      com_ptr<IDXGIResource1> dxgi_res;
      throw_if_failed(stage11_[i]->QueryInterface(IID_PPV_ARGS(dxgi_res.put())), "QueryInterface(IDXGIResource1)");
      HANDLE h = nullptr;
      throw_if_failed(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                   nullptr, &h),
                      "CreateSharedHandle(stage texture)");
      throw_if_failed(strong.d3d12->OpenSharedHandle(h, IID_PPV_ARGS(stage12_[i].put())),
                      "OpenSharedHandle(stage texture)");
      CloseHandle(h);
    }

    // ---- 強卡 D3D11 → D3D12 的同卡 fence（暫存環寫完才讓 COPY queue 動）----
    throw_if_failed(strong.dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(stage_fence11_.put())),
                    "ID3D11Device5::CreateFence");
    throw_if_failed(stage_fence11_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &stage_fence_share_),
                    "ID3D11Fence::CreateSharedHandle");
    throw_if_failed(strong.d3d12->OpenSharedHandle(stage_fence_share_, IID_PPV_ARGS(stage_fence12_.put())),
                    "OpenSharedHandle(stage fence)");

    // ---- 強卡 COPY queue ----
    {
      D3D12_COMMAND_QUEUE_DESC qd {};
      qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
      throw_if_failed(strong.d3d12->CreateCommandQueue(&qd, IID_PPV_ARGS(copy_q_.put())), "CreateCommandQueue(copy)");
    }
    copy_alloc_.resize(ring);
    copy_list_.resize(ring);
    copy_first_use_.assign(ring, true);
    for (UINT i = 0; i < ring; ++i) {
      throw_if_failed(strong.d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(copy_alloc_[i].put())),
                      "CreateCommandAllocator(copy)");
      // 新建的 list 本來就是關閉狀態，submit() 會先 Reset 再錄製
      throw_if_failed(strong.d3d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, copy_alloc_[i].get(), nullptr,
                                                      IID_PPV_ARGS(copy_list_[i].put())),
                      "CreateCommandList(copy)");
    }

    // ---- 跨卡 fence：copy 完成之後才 signal ----
    throw_if_failed(strong.d3d12->CreateFence(0, static_cast<D3D12_FENCE_FLAGS>(D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER),
                                              IID_PPV_ARGS(xfer_fence_.put())),
                    "CreateFence(cross-adapter)");
    throw_if_failed(strong.d3d12->CreateSharedHandle(xfer_fence_.get(), nullptr, GENERIC_ALL, nullptr, &xfer_fence_share_),
                    "CreateSharedHandle(xfer fence)");
    throw_if_failed(weak.d3d12->OpenSharedHandle(xfer_fence_share_, IID_PPV_ARGS(xfer_fence_weak_.put())),
                    "OpenSharedHandle(xfer fence)");

    // ---- 標頭：CPU 寫入 UPLOAD，COPY queue 搬進共享 heap ----
    hdr_upload_ = make_buffer(strong.d3d12.get(), D3D12_HEAP_TYPE_UPLOAD, static_cast<uint64_t>(ring) * 64ull,
                              D3D12_RESOURCE_STATE_GENERIC_READ);
    void *p = nullptr;
    D3D12_RANGE none {0, 0};
    throw_if_failed(hdr_upload_->Map(0, &none, &p), "Map(header upload)");
    hdr_map_ = static_cast<slot_header *>(p);

    // ---- 弱卡：接收端 queue／材質 ----
    {
      D3D12_COMMAND_QUEUE_DESC qd {};
      qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
      throw_if_failed(weak.d3d12->CreateCommandQueue(&qd, IID_PPV_ARGS(weak_q_.put())), "CreateCommandQueue(weak copy)");
      throw_if_failed(weak.d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(weak_alloc_.put())),
                      "CreateCommandAllocator(weak copy)");
      throw_if_failed(weak.d3d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, weak_alloc_.get(), nullptr,
                                                    IID_PPV_ARGS(weak_list_.put())),
                      "CreateCommandList(weak copy)");
      throw_if_failed(weak.d3d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(weak_fence_.put())),
                      "CreateFence(weak)");
    }

    {
      // 接收材質由弱卡 D3D11 建（NVENC 要吃 D3D11 材質），再開給 D3D12 當 COPY_DEST。
      // 反過來（D3D12 建、D3D11 開）在 NVIDIA→Intel 這組會回 E_INVALIDARG，這條方向才穩。
      D3D11_TEXTURE2D_DESC td {};
      td.Width = static_cast<UINT>(cfg_.width);
      td.Height = static_cast<UINT>(cfg_.height);
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = fmt;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
      throw_if_failed(weak.d3d11->CreateTexture2D(&td, nullptr, dest11_.put()), "CreateTexture2D(weak dest)");

      com_ptr<IDXGIResource1> dxgi_res;
      throw_if_failed(dest11_->QueryInterface(IID_PPV_ARGS(dxgi_res.put())), "QueryInterface(IDXGIResource1, weak)");
      throw_if_failed(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                   nullptr, &dest_share_),
                      "CreateSharedHandle(weak dest)");
      throw_if_failed(weak.d3d12->OpenSharedHandle(dest_share_, IID_PPV_ARGS(dest12_.put())),
                      "OpenSharedHandle(weak dest)");

      // D3D12 對 COMMON 狀態的資源有隱式提升（COMMON -> COPY_DEST），
      // 這張共享材質只會被 COPY queue 寫，所以不需要額外的 barrier。
    }

    hdr_readback_ = make_buffer(weak.d3d12.get(), D3D12_HEAP_TYPE_READBACK, static_cast<uint64_t>(ring) * 64ull,
                                D3D12_RESOURCE_STATE_COPY_DEST);
    {
      void *rp = nullptr;
      D3D12_RANGE none {0, 0};
      throw_if_failed(hdr_readback_->Map(0, &none, &rp), "Map(header readback)");
      hdr_read_map_ = static_cast<uint8_t *>(rp);
    }

    // ---- COPY queue timestamp（可選；不支援就只報 QPC）----
    {
      D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3 {};
      HRESULT hr = strong.d3d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3));
      const bool ts_wanted = std::getenv("PROBE_NO_TS") == nullptr;
      const bool ts_supported = SUCCEEDED(hr) && o3.CopyQueueTimestampQueriesSupported;
      std::fprintf(stdout, "[enc_probe] copy-queue timestamps: feature=%s enabled=%s\n",
                   ts_supported ? "yes" : "no", (ts_supported && ts_wanted) ? "yes" : "no");
      std::fflush(stdout);
      if (SUCCEEDED(hr) && o3.CopyQueueTimestampQueriesSupported && ts_wanted && cfg_.total_frames > 0) {
        D3D12_QUERY_HEAP_DESC qh {};
        qh.Type = D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP;
        qh.Count = static_cast<UINT>(cfg_.total_frames) * 2;
        hr = strong.d3d12->CreateQueryHeap(&qh, IID_PPV_ARGS(ts_heap_.put()));
        if (SUCCEEDED(hr)) {
          ts_readback_ = make_buffer(strong.d3d12.get(), D3D12_HEAP_TYPE_READBACK,
                                     static_cast<uint64_t>(cfg_.total_frames) * 16ull, D3D12_RESOURCE_STATE_COPY_DEST);
          void *tp = nullptr;
          D3D12_RANGE none {0, 0};
          hr = ts_readback_->Map(0, &none, &tp);
          if (SUCCEEDED(hr) && tp) {
            std::memset(tp, 0, static_cast<size_t>(cfg_.total_frames) * 16u);
            ts_map_ = static_cast<uint64_t *>(tp);
            hr = copy_q_->GetTimestampFrequency(&ts_freq_);
            if (SUCCEEDED(hr) && ts_freq_ > 0) {
              ts_frames_ = static_cast<uint32_t>(cfg_.total_frames);
            }
            else {
              // §REVIEW-1215 R089：下面會直接釋放 ts_readback_，釋放前先 Unmap（原本帶著映射釋放）
              ts_readback_->Unmap(0, nullptr);
              ts_map_ = nullptr;
            }
          }
        }
        if (ts_map_ == nullptr) {
          ts_heap_.reset();
          ts_readback_.reset();
          ts_freq_ = 0;
        }
      }
    }

    // 共享 heap 的資源建立時就是 COPY_DEST；本程式不會把它們拿去畫，故不需要再轉狀態
    // §REVIEW-1215 R089：不修——弱卡那顆（heap_res_weak_）以 COPY_DEST 建立卻只當 copy 來源，照 D3D12 的狀態規則應該用
    // COMMON；但改初始狀態要在兩張顯卡的機器上開 debug layer 實跑才知道兩家驅動的跨卡 heap 接不接受，手邊沒有能跑的機器

    std::fprintf(stdout,
                 "[enc_probe] cross-adapter heap up: %ux%u fmt=%s row_pitch=%u payload=%u B slot_stride=%u B ring=%u\n",
                 cfg_.width, cfg_.height, cfg_.nv12 ? "nv12" : "bgra", row_pitch_, payload_bytes_, slot_stride_, cfg_.ring);
    std::fflush(stdout);
  }

  void offload_path::start_watchers() {
    stage_watch_.start(stage_fence12_.get(), static_cast<uint32_t>(cfg_.total_frames), cfg_.t0_qpc);
    xfer_watch_.start(xfer_fence_.get(), static_cast<uint32_t>(cfg_.total_frames), cfg_.t0_qpc);
  }

  void offload_path::ensure_slot(uint32_t frame) {
    if (frame + 1u <= static_cast<uint32_t>(cfg_.ring)) {
      return;
    }
    const uint64_t need = static_cast<uint64_t>(frame) + 1ull - static_cast<uint64_t>(cfg_.ring);
    auto aborted = [&]() {
      return abort_ != nullptr && abort_->load(std::memory_order_relaxed);
    };
    bool counted = false;
    while (xfer_fence_->GetCompletedValue() < need) {
      if (aborted()) {
        throw probe_error("aborted while waiting for the copy queue", E_ABORT);
      }
      if (!counted) {
        ++dma_waits_;
        counted = true;
      }
      Sleep(0);
    }
    counted = false;
    while (released_.load(std::memory_order_acquire) < need) {
      if (aborted()) {
        throw probe_error("aborted while waiting for the weak consumer", E_ABORT);
      }
      if (!counted) {
        ++consumer_waits_;
        counted = true;
      }
      Sleep(0);
    }
  }

  void offload_path::submit(source_gen &src, uint32_t frame, uint64_t &submit_qpc) {
    const uint32_t slot = frame % static_cast<uint32_t>(cfg_.ring);
    const uint64_t seq = static_cast<uint64_t>(frame) + 1ull;
    const DXGI_FORMAT fmt = cfg_.nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;

    strong_->ctx->CopyResource(stage11_[slot].get(), src.texture());
    strong_->ctx4->Signal(stage_fence11_.get(), seq);

    const uint64_t t_submit = qpc_now();
    slot_header h {};
    h.magic = kSlotMagic;
    h.frame_index = frame;
    h.qpc_submit = t_submit;
    h.width = static_cast<uint32_t>(cfg_.width);
    h.height = static_cast<uint32_t>(cfg_.height);
    h.format = cfg_.nv12 ? 1u : 0u;
    h.row_pitch = row_pitch_;
    h.slot_index = slot;
    h.size_bytes = payload_bytes_;
    h.qpc_freq = static_cast<uint32_t>(qpc_freq());
    h.header_crc = header_crc(h);
    h.frame_index64 = static_cast<uint64_t>(frame);
    std::memcpy(hdr_map_ + slot, &h, sizeof(h));

    copy_q_->Wait(stage_fence12_.get(), seq);

    ID3D12GraphicsCommandList *list = copy_list_[slot].get();
    // CreateCommandList 回來的 list 已經在錄製狀態（第一次不能 Reset），之後才照一般流程
    if (copy_first_use_[slot]) {
      copy_first_use_[slot] = false;
    }
    else {
      throw_if_failed(copy_alloc_[slot]->Reset(), "Reset(copy allocator)");
      throw_if_failed(list->Reset(copy_alloc_[slot].get(), nullptr), "Reset(copy list)");
    }

    if (ts_map_) {
      list->EndQuery(ts_heap_.get(), D3D12_QUERY_TYPE_TIMESTAMP, frame * 2u);
    }

    // 64 B 標頭放在每格最前面，像素從 +512 開始（D3D12 placed footprint 要 512 對齊）
    list->CopyBufferRegion(heap_res_strong_.get(), static_cast<uint64_t>(slot) * slot_stride_,
                           hdr_upload_.get(), static_cast<uint64_t>(slot) * 64ull, 64);

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = heap_res_strong_.get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = static_cast<uint64_t>(slot) * slot_stride_ + kSlotHeaderArea;
    dst.PlacedFootprint.Footprint.Format = fmt;
    dst.PlacedFootprint.Footprint.Width = static_cast<UINT>(cfg_.width);
    dst.PlacedFootprint.Footprint.Height = static_cast<UINT>(cfg_.height);
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = row_pitch_;

    D3D12_TEXTURE_COPY_LOCATION s = {};
    s.pResource = stage12_[slot].get();
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;

    list->CopyTextureRegion(&dst, 0, 0, 0, &s, nullptr);

    if (ts_map_) {
      list->EndQuery(ts_heap_.get(), D3D12_QUERY_TYPE_TIMESTAMP, frame * 2u + 1u);
      list->ResolveQueryData(ts_heap_.get(), D3D12_QUERY_TYPE_TIMESTAMP, frame * 2u, 2,
                             ts_readback_.get(), static_cast<uint64_t>(frame) * 16ull);
    }

    throw_if_failed(list->Close(), "Close(copy list)");

    submit_qpc = t_submit;
    ID3D12CommandList *lists[] = {list};
    copy_q_->ExecuteCommandLists(1, lists);
    // copy 完成之後才 signal 跨卡 fence：queue 的 Signal 排在這一串 list 之後
    throw_if_failed(copy_q_->Signal(xfer_fence_.get(), seq), "Signal(xfer fence)");
    last_submitted_ = seq;
  }

  double offload_path::xfer_done_ms(uint64_t seq) const {
    if (seq == 0 || seq > xfer_watch_.ms.size()) {
      return 0.0;
    }
    return xfer_watch_.ms[seq - 1];
  }

  double offload_path::stage_done_ms(uint64_t seq) const {
    if (seq == 0 || seq > stage_watch_.ms.size()) {
      return 0.0;
    }
    // §REVIEW-1215 R089：stage watcher 是另一條執行緒，先以 acquire 讀它自己的 completed（配寫端的 release store），
    // 還沒寫到這個序號就回 0.0（呼叫端本來就把 0.0 當成「還沒有值」跳過），不再無同步地讀 ms[]
    if (stage_watch_.completed.load(std::memory_order_acquire) < seq) {
      return 0.0;
    }
    return stage_watch_.ms[seq - 1];
  }

  bool offload_path::consume(uint64_t seq, slot_header &hdr, bool &hdr_ok, double &copy_done_ms) {
    const uint32_t slot = static_cast<uint32_t>((seq - 1ull) % static_cast<uint64_t>(cfg_.ring));
    const DXGI_FORMAT fmt = cfg_.nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;

    if (weak_first_use_) {
      weak_first_use_ = false;
    }
    else {
      throw_if_failed(weak_alloc_->Reset(), "Reset(weak allocator)");
      throw_if_failed(weak_list_->Reset(weak_alloc_.get(), nullptr), "Reset(weak list)");
    }

    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = heap_res_weak_.get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = static_cast<uint64_t>(slot) * slot_stride_ + kSlotHeaderArea;
    src.PlacedFootprint.Footprint.Format = fmt;
    src.PlacedFootprint.Footprint.Width = static_cast<UINT>(cfg_.width);
    src.PlacedFootprint.Footprint.Height = static_cast<UINT>(cfg_.height);
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = row_pitch_;

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = dest12_.get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;

    weak_list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    weak_list_->CopyBufferRegion(hdr_readback_.get(), static_cast<uint64_t>(slot) * 64ull,
                                 heap_res_weak_.get(), static_cast<uint64_t>(slot) * slot_stride_, 64);
    throw_if_failed(weak_list_->Close(), "Close(weak list)");

    ID3D12CommandList *lists[] = {weak_list_.get()};
    weak_q_->ExecuteCommandLists(1, lists);
    throw_if_failed(weak_q_->Signal(weak_fence_.get(), seq), "Signal(weak fence)");
    weak_fence_value_ = seq;
    wait_fence(weak_fence_.get(), seq, "weak copy");
    copy_done_ms = qpc_ms(qpc_now() - cfg_.t0_qpc);

    std::memcpy(&hdr, hdr_read_map_ + static_cast<size_t>(slot) * 64u, sizeof(hdr));

    // 標頭契約驗證（設計 §4.4）：magic、幀號、尺寸、格式、pitch、slot 與 CRC 都要對
    hdr_ok = hdr.magic == kSlotMagic &&
             hdr.frame_index == static_cast<uint32_t>(seq - 1ull) &&
             hdr.frame_index64 == seq - 1ull &&
             hdr.width == static_cast<uint32_t>(cfg_.width) &&
             hdr.height == static_cast<uint32_t>(cfg_.height) &&
             hdr.format == (cfg_.nv12 ? 1u : 0u) &&
             hdr.row_pitch == row_pitch_ &&
             hdr.slot_index == slot &&
             hdr.size_bytes == payload_bytes_ &&
             hdr.header_crc == header_crc(hdr);
    return hdr_ok;
  }

  std::vector<double> offload_path::gpu_copy_ms() const {
    std::vector<double> out;
    if (!ts_map_ || ts_freq_ == 0) {
      return out;
    }
    for (uint32_t f = 0; f < ts_frames_; ++f) {
      const uint64_t a = ts_map_[static_cast<size_t>(f) * 2u];
      const uint64_t b = ts_map_[static_cast<size_t>(f) * 2u + 1u];
      if (b > a) {
        out.push_back(static_cast<double>(b - a) * 1000.0 / static_cast<double>(ts_freq_));
      }
    }
    return out;
  }

  void offload_path::finish() {
    stage_watch_.stop_join();
    xfer_watch_.stop_join();
    if (last_submitted_ > 0) {
      // 收尾：等 COPY queue 與弱卡 queue 都排空
      try {
        wait_fence(xfer_fence_.get(), last_submitted_, "final copy drain");
      }
      catch (const std::exception &) {
      }
      try {
        if (weak_fence_value_ > 0) {
          wait_fence(weak_fence_.get(), weak_fence_value_, "final weak drain");
        }
      }
      catch (const std::exception &) {
      }
    }
    if (hdr_map_) {
      hdr_upload_->Unmap(0, nullptr);
      hdr_map_ = nullptr;
    }
    if (hdr_read_map_) {
      hdr_readback_->Unmap(0, nullptr);
      hdr_read_map_ = nullptr;
    }
    if (ts_map_) {
      ts_readback_->Unmap(0, nullptr);
      ts_map_ = nullptr;
    }
    if (heap_share_) {
      CloseHandle(heap_share_);
      heap_share_ = nullptr;
    }
    if (stage_fence_share_) {
      CloseHandle(stage_fence_share_);
      stage_fence_share_ = nullptr;
    }
    if (xfer_fence_share_) {
      CloseHandle(xfer_fence_share_);
      xfer_fence_share_ = nullptr;
    }
    if (dest_share_) {
      CloseHandle(dest_share_);
      dest_share_ = nullptr;
    }
  }

}
