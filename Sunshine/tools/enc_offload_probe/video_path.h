// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marcelo Guibout
// 本檔的「強卡暫存環 + D3D12 COPY queue + cross-adapter heap + 弱卡只取最新一格」
// 移植自 neural-coprocessor 的 src/gpu0_stage.cpp、src/gpu1_context.cpp、
// src/dx11_producer.cpp（MIT License，Copyright (c) 2026 Marcelo Guibout）。
// 修改：移除 mgpu.ini／ReShade／NGX／diag，改成本程式的 64 B slot 標頭與 QPC 量測；
// 暫存環與共享環縮成 4 格；加入 copy queue timestamp query（若支援）與標頭驗證。
/**
 * @file video_path.h
 * @brief 強卡來源產生、暫存環、cross-adapter 搬移與弱卡接收（設計 §3／§4 方案 A）。
 */
#pragma once

#include "probe_common.h"

#include <atomic>
#include <thread>
#include <vector>

namespace probe {

  /// 一張卡上的 D3D11 + D3D12 裝置（同一個 DXGI adapter／LUID）
  struct gpu_device {
    std::string name;
    unsigned vendor_id = 0;
    uint64_t dedicated_vram_mb = 0;

    com_ptr<ID3D11Device> d3d11;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<ID3D11Device5> dev5;  ///< D3D11.4：fence
    com_ptr<ID3D11DeviceContext4> ctx4;  ///< D3D11.4：Signal
    com_ptr<ID3D12Device> d3d12;
  };

  /// 用指定 adapter 建 D3D11（FL 11_0，BGRA 支援）與 D3D12 裝置
  gpu_device create_gpu_device(IDXGIAdapter1 *adapter, const char *role);

  /// 來源畫面：每幀用 full-screen triangle + pixel shader 畫出不同內容，並把幀號畫進左上角
  class source_gen {
  public:
    void init(gpu_device &gpu, int width, int height, bool nv12);
    void render(uint64_t frame);

    ID3D11Texture2D *texture() const {
      return tex_.get();
    }

    DXGI_FORMAT dxgi_format() const {
      return nv12_ ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
    }

  private:
    com_ptr<ID3D11Texture2D> tex_;
    com_ptr<ID3D11RenderTargetView> rtv_y_;
    com_ptr<ID3D11RenderTargetView> rtv_uv_;
    com_ptr<ID3D11VertexShader> vs_;
    com_ptr<ID3D11PixelShader> ps_main_;
    com_ptr<ID3D11PixelShader> ps_uv_;
    com_ptr<ID3D11Buffer> cb_;
    ID3D11DeviceContext *ctx_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    bool nv12_ = false;
  };

  /// 跨卡搬移管線（強卡 -> 共享 heap -> 弱卡）
  class offload_path {
  public:
    struct setup {
      int width = 2160;
      int height = 2160;
      int ring = 4;
      bool nv12 = true;
      int total_frames = 1;
      uint64_t t0_qpc = 0;
    };

    ~offload_path() {
      // 例外路徑下也要把 fence 監看執行緒收掉，否則 std::thread 解構會 terminate
      try {
        finish();
      }
      catch (...) {
      }
    }

    void init(gpu_device &strong, gpu_device &weak, const setup &s);
    /// 兩個 fence 監看執行緒啟動（量測起點 t0）
    void start_watchers();
    /// 把來源複製進暫存環並送到共享 heap；submit_qpc 回傳提交時刻
    void submit(source_gen &src, uint32_t frame, uint64_t &submit_qpc);
    /// 重用自己的暫存格之前，等 DMA 與弱卡都放掉舊格
    void ensure_slot(uint32_t frame);

    uint64_t completed() const {
      return xfer_watch_.completed.load(std::memory_order_acquire);
    }

    double xfer_done_ms(uint64_t seq) const;
    double stage_done_ms(uint64_t seq) const;

    /// 弱卡：把第 seq 格從共享 heap 複製成 NVENC 吃的材質，並讀回標頭
    bool consume(uint64_t seq, slot_header &hdr, bool &hdr_ok, double &copy_done_ms);
    /// 弱卡已把這一格複製走，共享格可以重用
    void release(uint64_t seq) {
      released_.store(seq, std::memory_order_release);
    }

    /// 生產端等待暫存格時要能被弱卡端的錯誤打斷
    void set_abort_flag(std::atomic<bool> *flag) {
      abort_ = flag;
    }

    ID3D11Texture2D *nvenc_texture() const {
      return dest11_.get();
    }

    uint32_t row_pitch() const {
      return row_pitch_;
    }

    uint32_t slot_stride() const {
      return slot_stride_;
    }

    uint64_t payload_bytes() const {
      return payload_bytes_;
    }

    uint64_t dma_waits() const {
      return dma_waits_;
    }

    uint64_t consumer_waits() const {
      return consumer_waits_;
    }

    std::vector<double> gpu_copy_ms() const;

    void finish();

  private:
    struct fence_watcher {
      std::thread th;
      std::atomic<bool> stop {false};
      std::atomic<uint64_t> completed {0};
      std::vector<double> ms;
      HANDLE ev = nullptr;

      void start(ID3D12Fence *fence, uint32_t total, uint64_t t0_qpc);
      void stop_join();
    };

    void wait_fence(ID3D12Fence *fence, uint64_t value, const char *what);

    setup cfg_ {};
    gpu_device *strong_ = nullptr;
    gpu_device *weak_ = nullptr;

    // 共享資源
    com_ptr<ID3D12Heap> heap_;
    HANDLE heap_share_ = nullptr;
    com_ptr<ID3D12Heap> heap_weak_;
    com_ptr<ID3D12Resource> heap_res_strong_;
    com_ptr<ID3D12Resource> heap_res_weak_;
    uint64_t heap_bytes_ = 0;
    uint32_t slot_stride_ = 0;
    uint32_t payload_bytes_ = 0;
    uint32_t row_pitch_ = 0;

    // 強卡：暫存環（D3D11 材質 -> D3D12 讀）
    std::vector<com_ptr<ID3D11Texture2D>> stage11_;
    std::vector<com_ptr<ID3D12Resource>> stage12_;
    com_ptr<ID3D11Fence> stage_fence11_;
    com_ptr<ID3D12Fence> stage_fence12_;
    HANDLE stage_fence_share_ = nullptr;

    // 強卡：COPY queue
    com_ptr<ID3D12CommandQueue> copy_q_;
    std::vector<com_ptr<ID3D12CommandAllocator>> copy_alloc_;
    std::vector<com_ptr<ID3D12GraphicsCommandList>> copy_list_;
    std::vector<bool> copy_first_use_;  ///< D3D12 的 list 建好就是「錄製中」，第一次不用 Reset
    bool weak_first_use_ = true;
    com_ptr<ID3D12Fence> xfer_fence_;
    com_ptr<ID3D12Fence> xfer_fence_weak_;
    HANDLE xfer_fence_share_ = nullptr;

    // 標頭搬運（CPU 寫入 -> COPY queue 讀）
    com_ptr<ID3D12Resource> hdr_upload_;
    slot_header *hdr_map_ = nullptr;

    // 弱卡端
    com_ptr<ID3D12CommandQueue> weak_q_;
    com_ptr<ID3D12CommandAllocator> weak_alloc_;
    com_ptr<ID3D12GraphicsCommandList> weak_list_;
    com_ptr<ID3D12Fence> weak_fence_;
    com_ptr<ID3D12Resource> dest12_;
    com_ptr<ID3D11Texture2D> dest11_;
    HANDLE dest_share_ = nullptr;
    com_ptr<ID3D12Resource> hdr_readback_;
    uint8_t *hdr_read_map_ = nullptr;

    // copy queue GPU timestamp（可選）
    com_ptr<ID3D12QueryHeap> ts_heap_;
    com_ptr<ID3D12Resource> ts_readback_;
    uint64_t *ts_map_ = nullptr;
    uint64_t ts_freq_ = 0;
    uint32_t ts_frames_ = 0;

    fence_watcher stage_watch_;
    fence_watcher xfer_watch_;

    std::atomic<uint64_t> released_ {0};
    std::atomic<bool> *abort_ = nullptr;
    uint64_t dma_waits_ = 0;
    uint64_t consumer_waits_ = 0;
    uint64_t last_submitted_ = 0;
    uint64_t weak_fence_value_ = 0;
  };

}
