/**
 * @file src/platform/windows/display_palvr.cpp
 * @brief §PALVR-DIRECT：display_palvr_t，captureSource = 2。
 *
 * 從 palvr bridge 取元件寫好的並排貼圖。不讀 display_vr_t 的狀態，也不 GPU Wait 元件的 fence。
 * 元件沒連上、或 writer 心跳超過 1 秒時推黑幀；沒有畫面可交時最多每 100 ms 叫一次回呼，
 * 讓擷取執行緒停得下來，不會被 hang detector 當成卡死。
 * consumed 只在 shared fence 已經到該幀之後才 Signal。逾時先記著，完成再補還；同一個 generation
 * 連續超過 1 秒還沒到就 reinit，讓兩邊重握，不把序號往上補。
 * 遊戲貼圖尺寸與串流尺寸不同時，在這台擷取裝置上把整張並排畫面線性拉到顯示尺寸，不重接。
 * 共享 ring 是別的行程寫的：先 CopyResource 到這台裝置自己的貼圖再取樣。直接對開出來的貼圖建 SRV
 * 取樣會整片黑，而且那個 Draw 可能不結束，排在後面的擷取 fence 就永遠等不到。
 * 沒有合成器節拍：送出張數用額度壓在 client 幀率除以半速分頻，超過的不進編碼。
 */
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#if defined(_MSC_VER)
  #include <intrin.h>
#endif
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <d3dcompiler.h>

#include "display.h"
#include "display_vram.h"
#include "misc.h"
#include "utf_utils.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/platform/common.h"
#include "src/platform/windows/palvr_bridge_win.h"
#include "src/platform/windows/vr_mv_bridge_win.h"
#include "src/vr/palvr_abi.h"
#include "src/vr/vr_game_mv_job.h"
#include "src/vr/vr_mv_codec.h"
#include "src/vr/vr_mv_late.h"
#include "src/vr/vr_mv_pair.h"
#include "src/vr/vr_rate_guard.h"  // §VR-RATE-AUTO：發布擷取狀態給降速防護

namespace vr::mv_late {
  namespace {

    constexpr std::size_t k_queue_cap = 8;

    struct ticket_t {
      uint32_t frame = 0;
      uint64_t seq = 0;
      uint16_t gain_q10 = 1024;
      std::chrono::steady_clock::time_point deadline {};
      std::shared_ptr<void> keep;
      send_fn send = nullptr;
      std::vector<uint8_t> compressed;
    };

    struct late_state_t {
      std::mutex mtx;
      std::condition_variable cv;
      std::deque<ticket_t> q;
      bool stop = false;
      bool started = false;
      std::thread worker;
      std::atomic<uint64_t> sent {0};
      std::atomic<uint64_t> dropped {0};

      late_state_t() = default;
      late_state_t(const late_state_t &) = delete;
      late_state_t &operator=(const late_state_t &) = delete;

      ~late_state_t() {
        {
          std::lock_guard<std::mutex> lk(mtx);
          stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) {
          worker.join();
        }
      }
    };

    late_state_t &state() {
      static late_state_t s;
      return s;
    }

    bool try_send(ticket_t &t) {
      const std::shared_ptr<void> alive = t.keep;
      if (!alive || t.send == nullptr || t.compressed.empty()) {
        return false;
      }
      const int n = t.send(alive.get(), t.frame, 1, t.gain_q10, t.compressed.data(), t.compressed.size());
      return n > 0;
    }

    // 回傳 true＝還有沒配上、要等一下再拍的單。
    bool service(late_state_t &st, std::deque<ticket_t> &batch, std::vector<uint8_t> &payload, std::vector<uint8_t> &scratch, std::vector<uint8_t> &compressed) {
      const auto now = std::chrono::steady_clock::now();
      bool need_snap = false;
      for (const ticket_t &t : batch) {
        if (now < t.deadline && t.compressed.empty()) {
          need_snap = true;
          break;
        }
      }

      std::array<vrmv_desc_t, VRMV_SLOTS> descs {};
      std::size_t count = 0;
      vrmv_writer_block_t wb {};
      const bool snapped = need_snap && vr::mv_bridge::snapshot_latest(descs, count, nullptr, nullptr, &wb);

      std::deque<ticket_t> keep;
      for (ticket_t &t : batch) {
        if (now >= t.deadline) {
          st.dropped.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        if (!t.send || !t.keep) {
          st.dropped.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        if (!t.compressed.empty()) {
          if (try_send(t)) {
            st.sent.fetch_add(1, std::memory_order_relaxed);
          } else {
            keep.push_back(std::move(t));
          }
          continue;
        }
        if (!snapped) {
          keep.push_back(std::move(t));
          continue;
        }
        try {
          // last_matched 傳 0：這一張色幀自己的 MV，不能被較晚的串流幀已經配過的較新 id 擋成 already_used。
          // 這裡不更新擷取端的 last_matched，避免把游標往回撥。
          const vr::mv_pair::direct_match_t matched = vr::mv_pair::match_mv_direct(
            descs.data(),
            count,
            t.seq,
            0,
            0,
            0,
            0,
            wb.pending_mv_frame_id,
            wb.pending_gpu_done_qpc
          );
          if (matched.route == vr::mv_pair::pair_route_e::seq_hit && matched.result.hit) {
            if (!vr::mv_bridge::copy_payload(matched.result.matched, payload.data(), payload.size())) {
              keep.push_back(std::move(t));
              continue;
            }
            const float gain = static_cast<float>(t.gain_q10) / 1024.0f;
            compressed.clear();
            if (!vr::mv_codec::encode_rgba16f(matched.result.matched, payload.data(), matched.result.matched.payload_bytes, compressed, &scratch, gain) || compressed.empty()) {
              keep.push_back(std::move(t));
              continue;
            }
            t.compressed = std::move(compressed);
            if (try_send(t)) {
              st.sent.fetch_add(1, std::memory_order_relaxed);
            } else {
              keep.push_back(std::move(t));
            }
          } else if (matched.route == vr::mv_pair::pair_route_e::seq_miss || matched.route == vr::mv_pair::pair_route_e::seq_other) {
            // 要的那筆已被覆寫，或少一眼：再等也不會回來。
            st.dropped.fetch_add(1, std::memory_order_relaxed);
          } else {
            // seq_pending，或還沒有序號描述符（time_fallback）。不拿別幀的 MV 頂上。
            keep.push_back(std::move(t));
          }
        } catch (const std::exception &ex) {
          BOOST_LOG(warning) << "[VIPLE-VR-MV] late resend failed: " << ex.what();
          keep.push_back(std::move(t));
        }
      }

      if (keep.empty()) {
        return false;
      }
      {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (st.stop) {
          return false;
        }
        for (auto it = keep.rbegin(); it != keep.rend(); ++it) {
          st.q.push_front(std::move(*it));
        }
        while (st.q.size() > k_queue_cap) {
          st.q.pop_front();
          st.dropped.fetch_add(1, std::memory_order_relaxed);
        }
      }
      return true;
    }

    void thread_main(late_state_t *st) {
      platf::set_thread_name("palvr_mvlate");
      platf::adjust_thread_priority(platf::thread_priority_e::high);
      BOOST_LOG(info) << "[VIPLE-VR-MV] late resend armed";
      // MinGW 的 sleep_for(1ms) 實測會睡到 15 ms，補送會錯過頭盔的合成查詢。用高解析度 timer。
      const auto timer = platf::create_high_precision_timer();
      std::vector<uint8_t> payload(VRMV_SLOT_PAYLOAD_BYTES);
      std::vector<uint8_t> scratch;
      std::vector<uint8_t> compressed;
      for (;;) {
        std::deque<ticket_t> batch;
        {
          std::unique_lock<std::mutex> lk(st->mtx);
          st->cv.wait(lk, [&]() {
            return st->stop || !st->q.empty();
          });
          if (st->stop) {
            st->q.clear();
            return;
          }
          batch.swap(st->q);
        }
        bool waiting = false;
        try {
          waiting = service(*st, batch, payload, scratch, compressed);
        } catch (const std::exception &ex) {
          BOOST_LOG(warning) << "[VIPLE-VR-MV] late resend failed: " << ex.what();
          st->dropped.fetch_add(batch.size(), std::memory_order_relaxed);
        }
        if (!waiting) {
          continue;
        }
        if (timer && *timer) {
          timer->sleep_for(std::chrono::milliseconds(1));
        } else {
          platf::short_sleep(std::chrono::milliseconds(1));
        }
      }
    }

  }  // namespace

  void take_window(uint64_t &sent, uint64_t &drop) noexcept {
    late_state_t &st = state();
    sent = st.sent.exchange(0, std::memory_order_relaxed);
    drop = st.dropped.exchange(0, std::memory_order_relaxed);
  }

  void enqueue(uint32_t video_frame_index, uint64_t engine_frame_seq, uint16_t gain_q10, int64_t budget_us, const std::shared_ptr<void> &keep, send_fn send) {
    if (engine_frame_seq == 0 || !keep || send == nullptr) {
      return;
    }
    if (budget_us < 2000) {
      budget_us = 2000;
    } else if (budget_us > 200000) {
      budget_us = 200000;
    }
    if (gain_q10 == 0) {
      gain_q10 = 1024;
    }
    try {
      late_state_t &st = state();
      {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (st.stop) {
          return;
        }
        for (const ticket_t &e : st.q) {
          if (e.frame == video_frame_index && e.seq == engine_frame_seq) {
            return;
          }
        }
        if (!st.started) {
          st.worker = std::thread(thread_main, &st);
          st.started = true;
        }
        while (st.q.size() >= k_queue_cap) {
          st.q.pop_front();
          st.dropped.fetch_add(1, std::memory_order_relaxed);
        }
        ticket_t t;
        t.frame = video_frame_index;
        t.seq = engine_frame_seq;
        t.gain_q10 = gain_q10;
        t.deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(budget_us);
        t.keep = keep;
        t.send = send;
        st.q.push_back(std::move(t));
      }
      st.cv.notify_one();
    } catch (const std::exception &ex) {
      BOOST_LOG(warning) << "[VIPLE-VR-MV] late resend enqueue failed: " << utf_utils::acp_to_utf8(ex.what());
      state().dropped.fetch_add(1, std::memory_order_relaxed);
    }
  }

}  // namespace vr::mv_late

namespace platf::dxgi {
  using namespace std::literals;

  namespace {
    constexpr auto k_black_interval = 100ms;
    // 送出額度以「張」計。1_000_000 是一張，上限兩張；用整數，避免卡在 1 附近抖動。
    constexpr int64_t k_pace_unit = 1000000;
    constexpr int64_t k_pace_cap = k_pace_unit * 2;

    // 配對 MV 時 0.25 ms 的短等。Sleep 在 Windows 上通常到不了這個粒度，改成忙等並 pause。
    void cpu_pause() noexcept {
#if defined(_MSC_VER)
      _mm_pause();
#elif defined(__i386__) || defined(__x86_64__)
      __builtin_ia32_pause();
#endif
    }

    // 全螢幕三角形把整張並排貼圖拉到顯示尺寸。左半對左半、右半對右半，靠 UV 0..1 自然成立。
    constexpr const char k_palvr_scale_hlsl[] = R"hlsl(
struct VSOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
};
VSOut main_vs(uint id : SV_VertexID) {
  VSOut o;
  float2 t = float2(float((id << 1u) & 2u), float(id & 2u));
  o.uv = t;
  o.pos = float4(t.x * 2.0 - 1.0, 1.0 - t.y * 2.0, 0.5, 1.0);
  return o;
}
Texture2D tex0 : register(t0);
SamplerState samp0 : register(s0);
// PS 的輸入要與 VS 的輸出同一個結構：少了前面的 SV_Position，TEXCOORD0 會對到錯的暫存器（11-30 實測整片黑）
// 只有一層 mip。Sample() 配線性 mip 濾鏡會去混不存在的下一層，這張驅動上整片變 0。用 SampleLevel 固定第 0 層。
// z 放 0.5：z=0 又開深度裁切時，整張三角形會被近裁面丟掉，中間貼圖維持建立時的 0。
float4 main_ps(VSOut i) : SV_Target {
  return tex0.SampleLevel(samp0, i.uv, 0);
}
)hlsl";

    struct palvr_scale_pipe_t {
      vs_t vs;
      ps_t ps;
      sampler_state_t sampler;
      blend_t blend;
      raster_state_t raster;
      depth_stencil_state_t depth;
      texture2d_t mid;
      render_target_t rtv;
      texture2d_t src;       ///< ring 的本機複本。只給縮放取樣，不共享
      shader_res_t src_srv;
      uint64_t mid_gen = 0;
      UINT mid_w = 0;
      UINT mid_h = 0;
      uint64_t src_gen = 0;
      UINT src_w = 0;
      UINT src_h = 0;
      bool ready = false;
    };

    /// 畫完要還原。這個 immediate context 也給條碼的 Copy／Map 用，不能把 RTV 留在中間貼圖上。
    struct palvr_ctx_state_t {
      ID3D11DeviceContext *ctx = nullptr;
      D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
      ID3D11InputLayout *layout = nullptr;
      ID3D11VertexShader *vs = nullptr;
      ID3D11PixelShader *ps = nullptr;
      ID3D11ShaderResourceView *srv = nullptr;
      ID3D11SamplerState *sampler = nullptr;
      ID3D11RenderTargetView *rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      ID3D11DepthStencilView *dsv = nullptr;
      ID3D11BlendState *blend = nullptr;
      float blend_factor[4] = {};
      UINT sample_mask = 0xFFFFFFFFu;
      ID3D11DepthStencilState *depth = nullptr;
      UINT stencil_ref = 0;
      ID3D11RasterizerState *raster = nullptr;
      UINT vp_count = 0;
      D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};

      explicit palvr_ctx_state_t(ID3D11DeviceContext *context):
          ctx(context) {
        if (!ctx) {
          return;
        }
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->IAGetInputLayout(&layout);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->PSGetShaderResources(0, 1, &srv);
        ctx->PSGetSamplers(0, 1, &sampler);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
        ctx->OMGetBlendState(&blend, blend_factor, &sample_mask);
        ctx->OMGetDepthStencilState(&depth, &stencil_ref);
        ctx->RSGetState(&raster);
        vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx->RSGetViewports(&vp_count, vps);
      }

      palvr_ctx_state_t(const palvr_ctx_state_t &) = delete;
      palvr_ctx_state_t &operator=(const palvr_ctx_state_t &) = delete;

      ~palvr_ctx_state_t() {
        if (ctx) {
          ctx->IASetPrimitiveTopology(topo);
          ctx->IASetInputLayout(layout);
          ctx->VSSetShader(vs, nullptr, 0);
          ctx->PSSetShader(ps, nullptr, 0);
          ctx->PSSetShaderResources(0, 1, &srv);
          ctx->PSSetSamplers(0, 1, &sampler);
          ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
          ctx->OMSetBlendState(blend, blend_factor, sample_mask);
          ctx->OMSetDepthStencilState(depth, stencil_ref);
          ctx->RSSetState(raster);
          ctx->RSSetViewports(vp_count, vp_count ? vps : nullptr);
        }
        if (layout) {
          layout->Release();
        }
        if (vs) {
          vs->Release();
        }
        if (ps) {
          ps->Release();
        }
        if (srv) {
          srv->Release();
        }
        if (sampler) {
          sampler->Release();
        }
        for (auto *view : rtv) {
          if (view) {
            view->Release();
          }
        }
        if (dsv) {
          dsv->Release();
        }
        if (blend) {
          blend->Release();
        }
        if (depth) {
          depth->Release();
        }
        if (raster) {
          raster->Release();
        }
      }
    };

    void palvr_log_shader_blob(ID3DBlob *msg, bool failure) {
      if (!msg || msg->GetBufferSize() <= 1) {
        return;
      }
      const auto *text = static_cast<const char *>(msg->GetBufferPointer());
      const std::string_view body {text, msg->GetBufferSize() - 1};
      if (failure) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale shader: "sv << body;
      } else {
        BOOST_LOG(warning) << "[VIPLE-PALVR] scale shader: "sv << body;
      }
    }

    blob_t palvr_compile_scale_shader(const char *entry, const char *model) {
      DWORD flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifndef NDEBUG
      flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
      ID3DBlob *code = nullptr;
      ID3DBlob *msg = nullptr;
      const HRESULT hr = D3DCompile(k_palvr_scale_hlsl, sizeof(k_palvr_scale_hlsl) - 1, "palvr_scale.hlsl", nullptr, nullptr, entry, model, flags, 0, &code, &msg);
      blob_t code_b {code};
      blob_t msg_b {msg};
      if (FAILED(hr) || !code_b) {
        palvr_log_shader_blob(msg_b.get(), true);
        BOOST_LOG(error) << "[VIPLE-PALVR] scale shader compile failed entry="sv << entry << " model="sv << model
                         << " hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        return nullptr;
      }
      palvr_log_shader_blob(msg_b.get(), false);
      return code_b;
    }

    // 第一次要縮放才編 shader、建取樣與狀態。失敗由呼叫端 reinit。
    bool palvr_scale_init_shaders(ID3D11Device *device, palvr_scale_pipe_t &pipe) {
      if (pipe.ready) {
        return true;
      }
      if (!device) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale shader compile failed entry=device model=none hr=0x0"sv;
        return false;
      }
      blob_t vs_blob = palvr_compile_scale_shader("main_vs", "vs_4_0");
      blob_t ps_blob = palvr_compile_scale_shader("main_ps", "ps_4_0");
      if (!vs_blob || !ps_blob) {
        return false;
      }
      HRESULT hr = device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &pipe.vs);
      if (FAILED(hr) || !pipe.vs) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale CreateVertexShader failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }
      hr = device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &pipe.ps);
      if (FAILED(hr) || !pipe.ps) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale CreatePixelShader failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }

      D3D11_SAMPLER_DESC sd {};
      sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      sd.MaxAnisotropy = 1;
      sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
      sd.MinLOD = 0;
      sd.MaxLOD = D3D11_FLOAT32_MAX;
      hr = device->CreateSamplerState(&sd, &pipe.sampler);
      if (FAILED(hr) || !pipe.sampler) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale sampler failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }

      // BlendEnable 關掉時，Src/Dest/BlendOp 仍要是合法列舉。全 0 的 BlendOp 不是 ADD，
      // 有的驅動仍套 src*0+dst*0，畫出來整片黑。這裡明示不透明寫入。
      D3D11_BLEND_DESC bd {};
      bd.RenderTarget[0].BlendEnable = FALSE;
      bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
      bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
      bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
      bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
      bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
      bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
      bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      hr = device->CreateBlendState(&bd, &pipe.blend);
      if (FAILED(hr) || !pipe.blend) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale blend failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }

      D3D11_RASTERIZER_DESC rd {};
      rd.FillMode = D3D11_FILL_SOLID;
      rd.CullMode = D3D11_CULL_NONE;
      rd.DepthClipEnable = FALSE;
      hr = device->CreateRasterizerState(&rd, &pipe.raster);
      if (FAILED(hr) || !pipe.raster) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale rasterizer failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }

      D3D11_DEPTH_STENCIL_DESC dd {};
      dd.DepthEnable = FALSE;
      dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
      dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
      dd.StencilEnable = FALSE;
      hr = device->CreateDepthStencilState(&dd, &pipe.depth);
      if (FAILED(hr) || !pipe.depth) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale depth state failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe = palvr_scale_pipe_t {};
        return false;
      }
      pipe.ready = true;
      return true;
    }

    // 顯示尺寸或 generation 變了才重建中間貼圖。Bind 只有 RENDER_TARGET，畫完解綁再 CopyResource。
    bool palvr_scale_ensure_target(ID3D11Device *device, palvr_scale_pipe_t &pipe, uint64_t generation, UINT dst_w, UINT dst_h) {
      if (pipe.mid && pipe.rtv && pipe.mid_gen == generation && pipe.mid_w == dst_w && pipe.mid_h == dst_h) {
        return true;
      }
      pipe.rtv.reset();
      pipe.mid.reset();
      D3D11_TEXTURE2D_DESC td {};
      td.Width = dst_w;
      td.Height = dst_h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET;
      HRESULT hr = device->CreateTexture2D(&td, nullptr, &pipe.mid);
      if (FAILED(hr) || !pipe.mid) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale target "sv << dst_w << 'x' << dst_h << " failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe.mid.reset();
        pipe.rtv.reset();
        return false;
      }
      hr = device->CreateRenderTargetView(pipe.mid.get(), nullptr, &pipe.rtv);
      if (FAILED(hr) || !pipe.rtv) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale RTV failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe.mid.reset();
        pipe.rtv.reset();
        return false;
      }
      pipe.mid_gen = generation;
      pipe.mid_w = dst_w;
      pipe.mid_h = dst_h;
      return true;
    }

    // 取樣用的本機複本。跟 ring 同尺寸、同格式，不共享。generation 或尺寸變了才重建。
    bool palvr_scale_ensure_src(ID3D11Device *device, palvr_scale_pipe_t &pipe, uint64_t generation, UINT src_w, UINT src_h) {
      if (pipe.src && pipe.src_srv && pipe.src_gen == generation && pipe.src_w == src_w && pipe.src_h == src_h) {
        return true;
      }
      pipe.src_srv.reset();
      pipe.src.reset();
      D3D11_TEXTURE2D_DESC td {};
      td.Width = src_w;
      td.Height = src_h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      HRESULT hr = device->CreateTexture2D(&td, nullptr, &pipe.src);
      if (FAILED(hr) || !pipe.src) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale src "sv << src_w << 'x' << src_h << " failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe.src.reset();
        pipe.src_srv.reset();
        return false;
      }
      hr = device->CreateShaderResourceView(pipe.src.get(), nullptr, &pipe.src_srv);
      if (FAILED(hr) || !pipe.src_srv) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale src srv failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        pipe.src.reset();
        pipe.src_srv.reset();
        return false;
      }
      pipe.src_gen = generation;
      pipe.src_w = src_w;
      pipe.src_h = src_h;
      return true;
    }

    bool palvr_scale_prepare(ID3D11Device *device, palvr_scale_pipe_t &pipe, texture2d_t *tex, uint64_t generation, UINT dst_w, UINT dst_h, UINT src_w, UINT src_h) {
      if (!palvr_scale_init_shaders(device, pipe)) {
        return false;
      }
      if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale invalid size ring="sv << src_w << 'x' << src_h << " display="sv << dst_w << 'x' << dst_h;
        return false;
      }
      if (!palvr_scale_ensure_target(device, pipe, generation, dst_w, dst_h)) {
        return false;
      }
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        if (!tex[i]) {
          BOOST_LOG(error) << "[VIPLE-PALVR] scale tex["sv << i << "] missing; reinit"sv;
          return false;
        }
        D3D11_TEXTURE2D_DESC d {};
        tex[i]->GetDesc(&d);
        if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM || d.Width != src_w || d.Height != src_h) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] scale tex["sv << i << "] "sv << d.Width << 'x' << d.Height
                             << " fmt="sv << static_cast<uint32_t>(d.Format) << " != ring "sv << src_w << 'x' << src_h << "; reinit"sv;
          return false;
        }
      }
      // 不對 OpenSharedResource1 開出來的 ring 建 SRV。那張是別的行程寫的，shader 取樣讀到黑的。
      if (!palvr_scale_ensure_src(device, pipe, generation, src_w, src_h)) {
        return false;
      }
      return true;
    }

    // 呼叫端在這個函式返回後才 CopyResource。解構時先還原，中間貼圖就不會還綁在 RTV。
    bool palvr_scale_draw(ID3D11DeviceContext *ctx, palvr_scale_pipe_t &pipe, ID3D11ShaderResourceView *srv, UINT dst_w, UINT dst_h) {
      if (!ctx || !srv || !pipe.ready || !pipe.vs || !pipe.ps || !pipe.sampler || !pipe.blend || !pipe.raster || !pipe.depth || !pipe.rtv) {
        BOOST_LOG(error) << "[VIPLE-PALVR] scale draw missing pipeline; reinit"sv;
        return false;
      }
      palvr_ctx_state_t saved(ctx);
      D3D11_VIEWPORT vp {};
      vp.Width = static_cast<float>(dst_w);
      vp.Height = static_cast<float>(dst_h);
      vp.MinDepth = 0.0f;
      vp.MaxDepth = 1.0f;
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->IASetInputLayout(nullptr);
      ctx->VSSetShader(pipe.vs.get(), nullptr, 0);
      ctx->PSSetShader(pipe.ps.get(), nullptr, 0);
      ID3D11SamplerState *sampler = pipe.sampler.get();
      ctx->PSSetSamplers(0, 1, &sampler);
      ctx->PSSetShaderResources(0, 1, &srv);
      ctx->RSSetState(pipe.raster.get());
      ctx->RSSetViewports(1, &vp);
      ctx->OMSetBlendState(pipe.blend.get(), nullptr, 0xFFFFFFFFu);
      ctx->OMSetDepthStencilState(pipe.depth.get(), 0);
      ID3D11RenderTargetView *rtv = pipe.rtv.get();
      ctx->OMSetRenderTargets(1, &rtv, nullptr);
      const float clear[4] = {0.f, 0.f, 0.f, 0.f};
      ctx->ClearRenderTargetView(rtv, clear);
      ctx->Draw(3, 0);
      return true;
    }

    // 只在第一張縮放後叫一次。BGRA 四個點：左上、右上、左下、正中。Map 會等 GPU，所以呼叫端要排在 Signal 之後。
    void palvr_log_scale_readback(ID3D11Device *device, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, UINT w, UINT h, const char *tag) {
      if (!device || !ctx || !tex || w == 0 || h == 0) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] scale readback "sv << tag << " skipped"sv;
        return;
      }
      D3D11_TEXTURE2D_DESC td {};
      td.Width = w;
      td.Height = h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_STAGING;
      td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      texture2d_t staging;
      HRESULT hr = device->CreateTexture2D(&td, nullptr, &staging);
      if (FAILED(hr) || !staging) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] scale readback "sv << tag << " staging failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        return;
      }
      ctx->CopyResource(staging.get(), tex);
      D3D11_MAPPED_SUBRESOURCE mapped {};
      hr = ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
      if (FAILED(hr) || !mapped.pData) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] scale readback "sv << tag << " map failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr));
        return;
      }
      const auto sample = [&](UINT x, UINT y) -> uint32_t {
        const auto *row = static_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        uint32_t v = 0;
        std::memcpy(&v, row + static_cast<size_t>(x) * 4u, 4);
        return v;
      };
      const UINT xr = w - 1;
      const UINT yb = h - 1;
      const UINT xc = w / 2;
      const UINT yc = h / 2;
      const uint32_t p00 = sample(0, 0);
      const uint32_t pr0 = sample(xr, 0);
      const uint32_t p0b = sample(0, yb);
      const uint32_t pcc = sample(xc, yc);
      ctx->Unmap(staging.get(), 0);
      const auto bgra = [](uint32_t v) {
        return std::format("{:02X}{:02X}{:02X}{:02X}", v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu);
      };
      BOOST_LOG(info) << "[VIPLE-PALVR] scale readback "sv << tag << ' ' << w << 'x' << h
                      << " BGRA (0,0)="sv << bgra(p00)
                      << " ("sv << xr << ",0)="sv << bgra(pr0)
                      << " (0,"sv << yb << ")="sv << bgra(p0b)
                      << " ("sv << xc << ',' << yc << ")="sv << bgra(pcc);
    }

    // §VR-RAWDUMP（dev，比照 display_vr_t）：讓 direct 模式（如帕魯）也能傾印 144 Hz 未壓縮 BGRA 序列供離線 VMAF 基準使用
    void palvr_rawdump_step(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, uint64_t frame_id) {
      if (config::vr.dev_rawdump.empty() || !dev || !ctx || !tex) {
        return;
      }
      static std::atomic<bool> done {false};
      if (done.load(std::memory_order_relaxed)) {
        return;
      }
      int start_sec = 0, frames = 0;
      if (std::sscanf(config::vr.dev_rawdump.c_str(), "%d:%d", &start_sec, &frames) != 2 ||
          start_sec < 0 || frames <= 0 || frames > 2000) {
        return;
      }
      static struct raw_st_t {
        std::chrono::steady_clock::time_point armed_tp {};
        texture2d_t staging;
        UINT w = 0, h = 0;
        uint64_t first_id = 0, last_id = 0;
        int captured = 0;
        std::vector<uint8_t> buf;
      } st;

      const auto now = std::chrono::steady_clock::now();
      if (st.armed_tp == std::chrono::steady_clock::time_point {}) {
        st.armed_tp = now;
      }
      if (std::chrono::duration<double>(now - st.armed_tp).count() < static_cast<double>(start_sec)) {
        return;
      }

      D3D11_TEXTURE2D_DESC td {};
      tex->GetDesc(&td);
      if (td.Width == 0 || td.Height == 0 || (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM && td.Format != DXGI_FORMAT_R8G8B8A8_UNORM)) {
        return;
      }
      if (!st.staging || st.w != td.Width || st.h != td.Height) {
        D3D11_TEXTURE2D_DESC std_desc = td;
        std_desc.Usage = D3D11_USAGE_STAGING;
        std_desc.BindFlags = 0;
        std_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        std_desc.MiscFlags = 0;
        if (FAILED(dev->CreateTexture2D(&std_desc, nullptr, &st.staging))) {
          done = true;
          return;
        }
        st.w = td.Width;
        st.h = td.Height;
        st.captured = 0;
        st.buf.resize(static_cast<size_t>(frames) * st.w * st.h * 4u);
      }

      ctx->CopyResource(st.staging.get(), tex);
      D3D11_MAPPED_SUBRESOURCE m {};
      if (SUCCEEDED(ctx->Map(st.staging.get(), 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
        const size_t row_bytes = static_cast<size_t>(st.w) * 4u;
        uint8_t *dst = st.buf.data() + static_cast<size_t>(st.captured) * st.h * row_bytes;
        for (UINT y = 0; y < st.h; ++y) {
          std::memcpy(dst + static_cast<size_t>(y) * row_bytes, static_cast<const uint8_t *>(m.pData) + static_cast<size_t>(y) * m.RowPitch, row_bytes);
        }
        ctx->Unmap(st.staging.get(), 0);
        if (st.captured == 0) {
          st.first_id = frame_id;
        }
        st.last_id = frame_id;
        ++st.captured;
      }

      if (st.captured >= frames) {
        done = true;
        const auto path = platf::appdata() / std::format("rawdump_{}x{}_{}f.bgra", st.w, st.h, frames);
        const auto t0 = std::chrono::steady_clock::now();
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        const bool ok = ofs.good() && ofs.write(reinterpret_cast<const char *>(st.buf.data()), static_cast<std::streamsize>(st.buf.size())).good();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        BOOST_LOG(info) << "[VIPLE-VR-RAWDUMP] "sv << (ok ? "wrote "sv : "FAILED writing "sv) << frames << " frames "sv
                        << st.w << 'x' << st.h << " BGRA frame_id "sv << st.first_id << ".."sv << st.last_id
                        << " (palvr) to "sv << path.string() << " in "sv << ms << " ms"sv;
        st.buf.clear();
        st.buf.shrink_to_fit();
        st.staging.reset();
      }
    }
  }

  // §REVIEW-1215 R011：不修——在解構子做全域的 session／bridge 清理，舊物件比新場次的 init() 晚解構時會把新場次拆掉；沒進 capture() 就結束的清理維持原狀。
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

  struct display_palvr_t::palvr_mv_stats_t {
    uint64_t total = 0;
    uint64_t hits = 0;
    uint64_t seq_hit = 0;
    uint64_t seq_pending = 0;
    uint64_t seq_late = 0;  ///< 第一次是 seq_pending，短等之後配上的次數
    uint64_t seq_miss = 0;
    uint64_t time_fallback = 0;
    uint64_t used = 0;
    uint64_t pend = 0;
    uint64_t eye_inc = 0;
    uint64_t no_data = 0;
    uint64_t too_old = 0;
    uint64_t too_new = 0;
    uint64_t torn = 0;
    uint64_t enc_busy = 0;

    void reset() {
      *this = {};
    }
  };

  /// 跟 display_vr 的編碼器同一件事：擷取執行緒只複製 payload，量化與壓縮放背景。佇列滿了這張不帶 MV。
  struct display_palvr_t::palvr_mv_encoder_t {
    struct task_t {
      std::shared_ptr<::video::vr_game_mv_job_t> job;
      vrmv_desc_t desc {};
      std::vector<uint8_t> payload;
      float gain = 1.0f;
    };

    std::mutex mtx;
    std::condition_variable cv;
    std::deque<task_t> queue;
    std::vector<std::vector<uint8_t>> pool;
    bool stop = false;
    std::vector<uint8_t> planar_scratch;
    std::thread worker;

    palvr_mv_encoder_t() {
      worker = std::thread([this]() {
        worker_main();
      });
    }

    ~palvr_mv_encoder_t() {
      {
        std::lock_guard lk(mtx);
        stop = true;
      }
      cv.notify_all();
      if (worker.joinable()) {
        worker.join();
      }
    }

    std::vector<uint8_t> take_buffer() {
      std::lock_guard lk(mtx);
      if (!pool.empty()) {
        auto b = std::move(pool.back());
        pool.pop_back();
        return b;
      }
      return std::vector<uint8_t>(VRMV_SLOT_PAYLOAD_BYTES);
    }

    void give_back(std::vector<uint8_t> &&b) {
      std::lock_guard lk(mtx);
      if (b.size() == VRMV_SLOT_PAYLOAD_BYTES && pool.size() < 6) {
        pool.push_back(std::move(b));
      }
    }

    bool submit(const std::shared_ptr<::video::vr_game_mv_job_t> &job, const vrmv_desc_t &desc, std::vector<uint8_t> &&payload, float gain) {
      {
        std::lock_guard lk(mtx);
        if (queue.size() >= 4) {
          if (payload.size() == VRMV_SLOT_PAYLOAD_BYTES && pool.size() < 6) {
            pool.push_back(std::move(payload));
          }
          return false;
        }
        queue.push_back(task_t {job, desc, std::move(payload), gain});
      }
      cv.notify_one();
      return true;
    }

    void worker_main() {
      platf::set_thread_name("palvr_mvenc");
      // §REVIEW-1215 R011：執行緒入口不讓例外逃出（否則整個行程 std::terminate）；
      // 單張編碼失敗標 failed，結束時把所有還在佇列的 job 一併標 failed。
      try {
        for (;;) {
          task_t t;
          {
            std::unique_lock lk(mtx);
            cv.wait(lk, [this]() {
              return stop || !queue.empty();
            });
            if (stop) {
              break;
            }
            t = std::move(queue.front());
            queue.pop_front();
          }
          bool ok = false;
          try {
            ok = vr::mv_codec::encode_rgba16f(t.desc, t.payload.data(), t.desc.payload_bytes, t.job->compressed, &planar_scratch, t.gain);
          } catch (...) {
            ok = false;
          }
          if (!ok) {
            t.job->compressed.clear();
          }
          t.job->state.store(ok ? ::video::vr_game_mv_job_t::ready : ::video::vr_game_mv_job_t::failed, std::memory_order_release);
          try {
            give_back(std::move(t.payload));
          } catch (...) {
          }
        }
      } catch (...) {
      }
      std::deque<task_t> leftover;
      {
        std::lock_guard lk(mtx);
        leftover.swap(queue);
      }
      for (auto &t : leftover) {
        if (t.job) {
          t.job->compressed.clear();
          t.job->state.store(::video::vr_game_mv_job_t::failed, std::memory_order_release);
        }
      }
    }
  };

  void display_palvr_t::attach_game_mv(::video::vr_frame_meta_t &meta, uint64_t engine_frame_seq, int64_t present_ticks, int64_t gpu_done_ticks) {
    const int64_t freq = platf::qpc_frequency();
    const bool active = vr::mv_bridge::is_active();
    if (active) {
      const int fps = client_frame_rate > 0 ? client_frame_rate : 90;
      const int64_t vsync_ticks = freq > 0 ? freq / fps : 0;
      auto take_match = [&](vr::mv_pair::direct_match_t &out) -> bool {
        std::array<vrmv_desc_t, VRMV_SLOTS> mv_descs {};
        size_t mv_count = 0;
        if (!vr::mv_bridge::snapshot_latest(mv_descs, mv_count, nullptr, nullptr)) {
          return false;
        }
        vrmv_writer_block_t wb {};
        vr::mv_bridge::read_writer_block(wb, nullptr);
        // 時間窗的錨點用 gpu_done。present 太早，會把已經做完的那筆判成 too_new。
        const int64_t anchor = gpu_done_ticks != 0 ? gpu_done_ticks : present_ticks;
        out = vr::mv_pair::match_mv_direct(
          mv_descs.data(),
          mv_count,
          engine_frame_seq,
          anchor,
          last_matched_mv_frame_id_,
          vsync_ticks,
          freq,
          wb.pending_mv_frame_id,
          wb.pending_gpu_done_qpc
        );
        return true;
      };
      vr::mv_pair::direct_match_t matched {};
      if (take_match(matched)) {
        // 序號對上、MV 還沒進環：送出色幀前最多再等 2 ms，每 0.25 ms 重拍一次。
        // 等不到不擋色幀：標記 mv_seq_pending，影像送出後由晚到補送再配一次。
        bool seq_late = false;
        if (matched.route == vr::mv_pair::pair_route_e::seq_pending && freq > 0) {
          const int64_t t0 = platf::qpc_counter();
          const int64_t budget = freq * 2 / 1000;
          const int64_t step = freq / 4000 > 0 ? freq / 4000 : 1;
          while (budget > 0 && platf::qpc_counter() - t0 < budget) {
            const int64_t left = budget - (platf::qpc_counter() - t0);
            const int64_t slice = left < step ? left : step;
            const int64_t until = platf::qpc_counter() + (slice > 0 ? slice : 1);
            while (platf::qpc_counter() < until) {
              cpu_pause();
            }
            if (platf::qpc_counter() - t0 >= budget) {
              break;
            }
            vr::mv_pair::direct_match_t again {};
            if (!take_match(again)) {
              break;
            }
            matched = again;
            if (matched.route != vr::mv_pair::pair_route_e::seq_pending) {
              seq_late = matched.result.hit;
              break;
            }
          }
        }
        if (!mv_stats_) {
          mv_stats_ = std::make_shared<palvr_mv_stats_t>();
        }
        auto &st = *mv_stats_;
        ++st.total;
        if (seq_late) {
          ++st.seq_late;
        }
        const auto &result = matched.result;
        switch (matched.route) {
          case vr::mv_pair::pair_route_e::seq_hit:
            ++st.seq_hit;
            break;
          case vr::mv_pair::pair_route_e::seq_pending:
            ++st.seq_pending;
            // 色幀不等這一筆。倍數用目前的平滑值，跟命中時同一套；廣播端用幀號登記晚到補送。
            if (engine_frame_seq != 0) {
              float pending_gain = 1.0f;
              if (mv_stream_period_ > 0.0 && mv_game_period_ > 0.0) {
                pending_gain = static_cast<float>(std::clamp(mv_stream_period_ / mv_game_period_, 0.1, 4.0));
              }
              meta.game_mv_meta.gain_q10 = static_cast<uint16_t>(std::clamp(std::lround(pending_gain * 1024.0f), 1L, 65535L));
              meta.mv_seq_pending = true;
            }
            break;
          case vr::mv_pair::pair_route_e::seq_miss:
            ++st.seq_miss;
            break;
          case vr::mv_pair::pair_route_e::time_fallback:
            ++st.time_fallback;
            break;
          case vr::mv_pair::pair_route_e::seq_other:
            break;
        }
        if (result.hit) {
          if (!mv_encoder_) {
            mv_encoder_ = std::make_shared<palvr_mv_encoder_t>();
          }
          auto &enc = *mv_encoder_;
          std::vector<uint8_t> buf = enc.take_buffer();
          if (!vr::mv_bridge::copy_payload(result.matched, buf.data(), buf.size())) {
            ++st.torn;
            enc.give_back(std::move(buf));
          } else {
            last_matched_mv_frame_id_ = result.matched.mv_frame_id;
            uint8_t codec_flags = ((result.matched.flags & VRMV_F_HAS_DEPTH) != 0) ? vr::mv_codec::k_flag_has_depth : 0u;
            if ((result.matched.flags & VRMV_F_RESET) != 0) {
              codec_flags |= vr::mv_codec::k_flag_reset;
            }
            if (freq > 0) {
              const int64_t ticks = present_ticks - mv_last_encoded_present_;
              if (mv_last_encoded_present_ != 0 && ticks > 0 && ticks < freq / 5) {
                mv_stream_period_ = mv_stream_period_ > 0.0 ? (mv_stream_period_ * 7.0 + static_cast<double>(ticks)) / 8.0 : static_cast<double>(ticks);
              }
              const uint64_t did = result.matched.mv_frame_id - mv_last_gain_frame_id_;
              const int64_t gticks = result.matched.game_present_qpc - mv_last_gain_present_;
              if (mv_last_gain_frame_id_ != 0 && did >= 1 && did <= 8 && gticks > 0 && gticks < freq / 4) {
                const double per = static_cast<double>(gticks) / static_cast<double>(did);
                mv_game_period_ = mv_game_period_ > 0.0 ? (mv_game_period_ * 7.0 + per) / 8.0 : per;
              }
              mv_last_gain_frame_id_ = result.matched.mv_frame_id;
              mv_last_gain_present_ = result.matched.game_present_qpc;
            }
            float mv_gain = 1.0f;
            if (mv_stream_period_ > 0.0 && mv_game_period_ > 0.0) {
              mv_gain = static_cast<float>(std::clamp(mv_stream_period_ / mv_game_period_, 0.1, 4.0));
            }
            auto job = std::make_shared<::video::vr_game_mv_job_t>();
            if (!enc.submit(job, result.matched, std::move(buf), mv_gain)) {
              ++st.enc_busy;
            } else {
              meta.game_mv = job;
              meta.game_mv_meta.mv_frame_id = result.matched.mv_frame_id;
              meta.game_mv_meta.game_present_qpc = result.matched.game_present_qpc;
              uint16_t tx_w = 0;
              uint16_t tx_h = 0;
              vr::mv_codec::output_grid_dims(result.matched, tx_w, tx_h);
              meta.game_mv_meta.grid_w = tx_w;
              meta.game_mv_meta.grid_h = tx_h;
              meta.game_mv_meta.k_step = 1;
              meta.game_mv_meta.gain_q10 = static_cast<uint16_t>(std::clamp(std::lround(mv_gain * 1024.0f), 1L, 65535L));
              meta.game_mv_meta.flags = codec_flags;
              meta.game_mv_meta.desc_flags = result.matched.flags;
              ++st.hits;
            }
          }
        } else {
          switch (result.miss_reason) {
            case vr::mv_pair::miss_reason_e::no_data:
              if (matched.route != vr::mv_pair::pair_route_e::seq_miss) {
                ++st.no_data;
              }
              break;
            case vr::mv_pair::miss_reason_e::too_old:
              ++st.too_old;
              break;
            case vr::mv_pair::miss_reason_e::too_new:
              ++st.too_new;
              break;
            case vr::mv_pair::miss_reason_e::missing_eye:
              ++st.eye_inc;
              break;
            case vr::mv_pair::miss_reason_e::already_used:
              ++st.used;
              meta.game_mv_meta.repeat_marker = true;
              if (mv_stream_period_ > 0.0 && mv_game_period_ > 0.0) {
                const float mv_gain = static_cast<float>(std::clamp(mv_stream_period_ / mv_game_period_, 0.1, 4.0));
                meta.game_mv_meta.gain_q10 = static_cast<uint16_t>(std::clamp(std::lround(mv_gain * 1024.0f), 1L, 65535L));
              }
              break;
            case vr::mv_pair::miss_reason_e::torn:
              ++st.torn;
              break;
            case vr::mv_pair::miss_reason_e::pending:
              // 序號路徑的 pending 已經記在 seqPending。pend 只算時間窗自己的 pending。
              if (matched.route != vr::mv_pair::pair_route_e::seq_pending) {
                ++st.pend;
              }
              break;
            default:
              break;
          }
        }
      }
    }

    mv_last_encoded_present_ = present_ticks;
    const int64_t now = platf::qpc_counter();
    if (mv_last_log_qpc_ == 0) {
      mv_last_log_qpc_ = now;
    }
    if (mv_stats_ && freq > 0 && now - mv_last_log_qpc_ >= freq * 10 && (mv_stats_->total > 0 || active)) {
      vrmv_writer_block_t wb {};
      uint64_t mv_gen = 0;
      vr::mv_bridge::read_writer_block(wb, &mv_gen);
      const auto &st = *mv_stats_;
      uint64_t late_sent = 0;
      uint64_t late_drop = 0;
      ::vr::mv_late::take_window(late_sent, late_drop);
      BOOST_LOG(info) << "[VIPLE-VR-MV] 10s: gen="sv << mv_gen
                      << " hit="sv << st.hits << '/' << st.total
                      << " seqHit="sv << st.seq_hit
                      << " seqPending="sv << st.seq_pending
                      << " seqLate="sv << st.seq_late
                      << " seqLateSent="sv << late_sent
                      << " seqLateDrop="sv << late_drop
                      << " seqMiss="sv << st.seq_miss
                      << " timeFallback="sv << st.time_fallback
                      << " used="sv << st.used
                      << " pend="sv << st.pend
                      << " eyeInc="sv << st.eye_inc
                      << " noData="sv << st.no_data
                      << " tooOld="sv << st.too_old
                      << " tooNew="sv << st.too_new
                      << " torn="sv << st.torn
                      << " encBusy="sv << st.enc_busy;
      mv_stats_->reset();
      mv_last_log_qpc_ = now;
    }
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
        ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::unknown), std::memory_order_relaxed);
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
    ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::no_source), std::memory_order_relaxed);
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
      bool scale = false;
      UINT tex_w = 0;
      UINT tex_h = 0;
    } ring;

    const int budget_ms = std::clamp(config::vr.capture_late_max_ms, 20, 250);
    const int64_t qpf = platf::qpc_frequency();
    const int64_t keepalive_ticks = qpf > 0 ? qpf / 10 : 0;
    uint32_t last_open_hr = 0;
    bool open_hr_logged = false;
    palvr_scale_pipe_t scale_pipe;
    uint64_t scale_logged_gen = 0;
    bool scale_readback_done = false;  // 第一張縮放才讀回 4 個像素
    uint64_t scaled_window = 0;
    uint64_t paced_window = 0;  // 這 10 秒因送出上限丟掉、沒進編碼的張數
    auto scale_log_at = std::chrono::steady_clock::now();
    // 額度只在這條擷取迴圈。開場給一張；之後才依影像時間累積，停頓最多留兩張。
    int64_t pace_credit = 0;
    int64_t pace_last_real_ns = 0;  // 最近一張「有新遊戲幀」（沒有 REPEATED）送出的影像時間
    int64_t pace_last_ns = 0;
    int pace_applied_fps = 0;
    int pace_applied_div = 0;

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

    // keepalive 有 100 ms 節流。要離開這條迴圈（reinit 或裝置遺失）之前先問一次，場次正在停就回 ok，
    // 不要改走重建；重建會讓 video 執行緒晚點才結束，hang detector 等的就是它。
    auto session_stopping = [&]() -> bool {
      last_push_qpc_ = platf::qpc_counter();
      return !push_captured_image_cb(nullptr, false);
    };

    // 逾時或無效、shared fence 還沒到的 consumed 值。0＝沒有待還。
    // 同一個 generation 從第一次沒還開始算，超過 1 秒就 reinit，不把序號往上補。
    uint64_t owed_fence = 0;
    uint64_t owed_gen = 0;
    int64_t owed_since_qpc = 0;
    bool signal_failed_logged = false;

    // fence 值可以拿來還：非 0、不是裝置遺失的 UINT64_MAX、而且比已經 Signal 的值新。
    auto fence_reasonable = [&](uint64_t value) {
      return value != 0 && value != UINT64_MAX && value > ring.last_signaled;
    };

    auto remember_owed = [&](uint64_t value) {
      if (!ring.open || !fence_reasonable(value)) {
        return;
      }
      if (owed_fence != 0 && owed_gen == ring.generation && value < owed_fence) {
        return;
      }
      if (owed_fence == 0 || owed_gen != ring.generation) {
        owed_since_qpc = platf::qpc_counter();
      }
      owed_fence = value;
      owed_gen = ring.generation;
    };

    // §REVIEW-1215 R011：檢查 Signal 的 HRESULT；失敗時不更新 last_signaled、不清 owed，保留待還值重試，
    // 並記成 owed 讓 service_owed() 在 1 秒後要求 reinit。
    auto signal_consumed = [&](uint64_t value) -> bool {
      const bool covers = owed_fence != 0 && ring.generation == owed_gen && value >= owed_fence && value != 0 && value != UINT64_MAX;
      if (!ring.consumed || !device_ctx4 || value == 0 || value == UINT64_MAX || value <= ring.last_signaled) {
        // 已經 Signal 過更高的值，這張也算還了。fence 物件不在時不能清，下一輪還要補。
        if (covers && ring.consumed && value <= ring.last_signaled) {
          owed_fence = 0;
          owed_gen = 0;
          owed_since_qpc = 0;
        }
        return true;
      }
      const HRESULT hr = device_ctx4->Signal(ring.consumed.get(), value);
      if (FAILED(hr)) {
        if (!signal_failed_logged) {
          signal_failed_logged = true;
          BOOST_LOG(warning) << "[VIPLE-PALVR] consumed fence Signal failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr))
                             << " value="sv << value;
        }
        remember_owed(value);
        return false;
      }
      device_ctx4->Flush();
      ring.last_signaled = value;
      signal_failed_logged = false;
      if (covers) {
        owed_fence = 0;
        owed_gen = 0;
        owed_since_qpc = 0;
      }
      return true;
    };

    // 回傳 1＝到值，0＝還沒到（逾時，或被舊登記提早叫醒），-1＝裝置遺失。只在 CPU 等，不呼叫 ID3D11DeviceContext4::Wait。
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
      WaitForSingleObject(fence_evt, ms);
      observed = fence->GetCompletedValue();
      if (observed == UINT64_MAX) {
        return -1;
      }
      // §REVIEW-1204 U040#1：只認完成值，不認事件。SetEventOnCompletion 的登記取消不了：上一幀逾時（或同一幀前面的切片）
      // 留下的登記，會在較小的值完成時把這個 auto-reset 事件設起來，這時 observed 還不到 value；以前當成到值，
      // 就去複製、編碼 GPU 還沒寫完的畫面。被舊登記叫醒就回 0，下面的迴圈在預算內重新登記再等。
      return observed >= value ? 1 : 0;
    };

    auto consider_black = [&]() -> capture_e {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_black_ >= k_black_interval) {
        return push_black(push_captured_image_cb, pull_free_image_cb);
      }
      return keepalive();
    };

    // timeout＝繼續迴圈。ok＝這場要停（push 回 false）。reinit＝超過 1 秒或裝置遺失。
    // 逾時檢查是看完成值，不在這裡長等，擷取迴圈才回得了呼叫端。
    auto service_owed = [&]() -> capture_e {
      if (owed_fence == 0) {
        return capture_e::timeout;
      }
      if (ring.open && ring.generation == owed_gen && ring.shared) {
        const uint64_t done = ring.shared->GetCompletedValue();
        if (done == UINT64_MAX) {
          vr::palvr::request_bye(PALVR_BYE_DEVICE_LOST);
          if (session_stopping()) {
            return capture_e::ok;
          }
          BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
          return capture_e::reinit;
        }
        if (done >= owed_fence) {
          const uint64_t v = owed_fence;
          if (signal_consumed(v)) {
            BOOST_LOG(info) << "[VIPLE-PALVR] repaid consumed fence="sv << v << " completed="sv << done;
          }
          return capture_e::timeout;
        }
      } else if (ring.open && ring.generation != owed_gen) {
        owed_fence = 0;
        owed_gen = 0;
        owed_since_qpc = 0;
        return capture_e::timeout;
      }
      if (qpf > 0 && owed_since_qpc != 0 && platf::qpc_counter() - owed_since_qpc >= qpf) {
        if (session_stopping()) {
          return capture_e::ok;
        }
        BOOST_LOG(warning) << "[VIPLE-PALVR] shared fence unpaid for 1s gen="sv << owed_gen << " fence="sv << owed_fence << "; reinit"sv;
        return capture_e::reinit;
      }
      return capture_e::timeout;
    };

    while (true) {
      {
        const auto now = std::chrono::steady_clock::now();
        if (now - scale_log_at >= 10s) {
          // ring 開著就印：scaled 是這段縮放複製的張數（尺寸相同為 0），paced 是送出上限丟掉的張數。
          // 還沒接到畫面時不印。純條碼探針不走這條迴圈。
          if (ring.open || scaled_window != 0 || paced_window != 0) {
            BOOST_LOG(info) << "[VIPLE-PALVR] 10s: scaled="sv << scaled_window << " paced="sv << paced_window;
          }
          scaled_window = 0;
          paced_window = 0;
          scale_log_at = now;
        }
      }
      if (device && device->GetDeviceRemovedReason() != S_OK) {
        BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
        return capture_e::reinit;
      }

      const auto src = vr::palvr::source();
      const auto ph = vr::palvr::phase();
      const bool live = src.ready && ph == vr::palvr::phase_e::live;
      if (!live) {
        ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::no_source), std::memory_order_relaxed);
        if (ring.open) {
          if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
            return owed_r;
          }
          // 還有待還的 fence 時留著 ring，下一輪才觀察得到完成值。關掉就只能等 1 秒後重握。
          if (owed_fence == 0 || owed_gen != ring.generation) {
            ring = ring_t {};
          }
        } else if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
          return owed_r;
        }
        if (const auto r = consider_black(); r != capture_e::timeout) {
          return r;
        }
        Sleep(10);
        continue;
      }

      if (!ring.open || ring.generation != src.generation) {
        // 換了 generation 就是新的一場握手，舊的待還值不能拿去 Signal 新的 fence。
        if (owed_gen != 0 && src.generation != 0 && src.generation != owed_gen) {
          owed_fence = 0;
          owed_gen = 0;
          owed_since_qpc = 0;
        }
        ring = ring_t {};
        DXGI_ADAPTER_DESC adesc {};
        adapter->GetDesc(&adesc);
        if (src.luid_low != adesc.AdapterLuid.LowPart || src.luid_high != adesc.AdapterLuid.HighPart) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] frame source gen="sv << src.generation << " is on a different adapter; reinit"sv;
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
          if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            BOOST_LOG(warning) << "[VIPLE-PALVR] ring "sv << d.Width << 'x' << d.Height << " fmt="sv << static_cast<uint32_t>(d.Format)
                               << " != display "sv << width << 'x' << height << "; reinit"sv;
            return capture_e::reinit;
          }
          // §REVIEW-1215 R011：不縮放時原本只驗 tex[0]，這裡一併確認所有 slot 的格式與尺寸一致，
          // 避免後續 CopyResource 靜默失敗。
          for (uint32_t i = 1; i < PALVR_TEX_COUNT; ++i) {
            if (!ring.tex[i]) {
              BOOST_LOG(warning) << "[VIPLE-PALVR] ring tex["sv << i << "] missing; reinit"sv;
              return capture_e::reinit;
            }
            D3D11_TEXTURE2D_DESC di {};
            ring.tex[i]->GetDesc(&di);
            if (di.Format != d.Format || di.Width != d.Width || di.Height != d.Height) {
              BOOST_LOG(warning) << "[VIPLE-PALVR] ring tex["sv << i << "] "sv << di.Width << 'x' << di.Height
                                 << " fmt="sv << static_cast<uint32_t>(di.Format) << " != tex[0] "sv << d.Width << 'x' << d.Height
                                 << " fmt="sv << static_cast<uint32_t>(d.Format) << "; reinit"sv;
              return capture_e::reinit;
            }
          }
          // 尺寸不同不重接。寬高以貼圖描述為準，下面才建縮放資源。
          if (d.Width != static_cast<UINT>(width) || d.Height != static_cast<UINT>(height)) {
            ring.scale = true;
            ring.tex_w = d.Width;
            ring.tex_h = d.Height;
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
          if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
            return owed_r;
          }
          if (const auto r = keepalive(); r != capture_e::timeout) {
            return r;
          }
          Sleep(100);
          continue;
        }
        if (ring.scale) {
          if (scale_logged_gen != src.generation) {
            BOOST_LOG(info) << "[VIPLE-PALVR] scaling ring "sv << ring.tex_w << 'x' << ring.tex_h << " -> display "sv << width << 'x' << height;
            scale_logged_gen = src.generation;
          }
          if (!palvr_scale_prepare(device.get(), scale_pipe, ring.tex, src.generation, static_cast<UINT>(width), static_cast<UINT>(height), ring.tex_w, ring.tex_h)) {
            ring = ring_t {};
            return capture_e::reinit;
          }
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
        if (ring.scale) {
          BOOST_LOG(info) << "[VIPLE-PALVR] opened gen="sv << src.generation << " ring="sv << ring.tex_w << 'x' << ring.tex_h;
        } else {
          BOOST_LOG(info) << "[VIPLE-PALVR] opened gen="sv << src.generation << " ring="sv << width << 'x' << height;
        }
        ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::live), std::memory_order_relaxed);
      }

      if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
        return owed_r;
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
        // 無效描述符不代表複製已結束。fence 合理而且 shared fence 已經到，才還；否則先記著。
        bool gave_back = false;
        if (fence_reasonable(desc.fence_value) && ring.shared) {
          const uint64_t done = ring.shared->GetCompletedValue();
          if (done == UINT64_MAX) {
            vr::palvr::request_bye(PALVR_BYE_DEVICE_LOST);
            if (session_stopping()) {
              return capture_e::ok;
            }
            BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
            return capture_e::reinit;
          }
          if (done >= desc.fence_value) {
            signal_consumed(desc.fence_value);
            gave_back = true;
          } else {
            remember_owed(desc.fence_value);
          }
        }
        vr::palvr::note_consume(gave_back ? desc.fence_value : 0, desc.frame_seq, 0, skipped, 0, 1);
        if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
          return owed_r;
        }
        if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }

      const int fps = client_frame_rate > 0 ? client_frame_rate : 90;
      // §REVIEW-1215 R011：第一次等待也要受剩餘 budget 限制，不能超過 capture_late_max_ms
      const uint32_t first_ms = std::min<uint32_t>(static_cast<uint32_t>(std::max(1, 1000 / fps)), static_cast<uint32_t>(budget_ms));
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
        // 同一個 generation 只是暫時 not-ready：這張先記著，完成再還。generation 換了就交給下面的重開。
        if (vr::palvr::source().generation == ring.generation && fence_reasonable(desc.fence_value) && ring.shared) {
          const uint64_t done = ring.shared->GetCompletedValue();
          if (done != UINT64_MAX && done >= desc.fence_value) {
            signal_consumed(desc.fence_value);
          } else if (done != UINT64_MAX) {
            remember_owed(desc.fence_value);
          }
        }
        continue;
      }
      if (wr < 0 || (device && device->GetDeviceRemovedReason() != S_OK)) {
        vr::palvr::request_bye(PALVR_BYE_DEVICE_LOST);
        if (device && device->GetDeviceRemovedReason() != S_OK) {
          if (session_stopping()) {
            return capture_e::ok;
          }
          BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
          return capture_e::reinit;
        }
        BOOST_LOG(warning) << "[VIPLE-PALVR] fence device lost seq="sv << desc.frame_seq;
        if (fence_reasonable(desc.fence_value)) {
          remember_owed(desc.fence_value);
        }
        if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
          return owed_r;
        }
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
        // 還沒到值就不 Signal。先記待還的值，完成了再補；連續超過 1 秒改 reinit。
        bool gave_back = false;
        if (ring.shared) {
          const uint64_t done = ring.shared->GetCompletedValue();
          if (done == UINT64_MAX) {
            vr::palvr::request_bye(PALVR_BYE_DEVICE_LOST);
            if (session_stopping()) {
              return capture_e::ok;
            }
            BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
            return capture_e::reinit;
          }
          if (fence_reasonable(desc.fence_value) && done >= desc.fence_value) {
            signal_consumed(desc.fence_value);
            gave_back = true;
          } else if (fence_reasonable(desc.fence_value)) {
            remember_owed(desc.fence_value);
          }
        } else if (fence_reasonable(desc.fence_value)) {
          remember_owed(desc.fence_value);
        }
        vr::palvr::note_consume(gave_back ? desc.fence_value : 0, desc.frame_seq, 0, skipped, 1, 0);
        if (const auto owed_r = service_owed(); owed_r != capture_e::timeout) {
          return owed_r;
        }
        if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }

      const auto frame_ts = frame_timestamp_from_qpc(desc.present_ticks);
      // 沒有合成器：送出上限＝client 幀率／rate_div（全速時 div 當 1），半速不再另做一套時間門檻。
      // 額度以張計。每張用影像時間差累積，停頓再久最多留 2 張；滿 1 張才複製並扣 1。
      // 幀率或半速一切換，不足 1 張就補到 1，這張照送。時間倒退不累積、錨點不往回撥。
      // client 幀率 <= 0（條碼自測、還沒有 client）不進這裡，維持每張都送。
      // display_vr 會讀 vr_rate_pub_last_sent_ns、編碼執行緒也會寫；這裡決定送出時照樣更新。
      {
        const int live_fps = client_frame_rate_live.load(std::memory_order_relaxed);
        const int pace_fps = live_fps > 0 ? live_fps : client_frame_rate;
        if (pace_fps > 0) {
          int rate_div = ::video::vr_rate_pub_div.load(std::memory_order_relaxed);
          if (rate_div < 1) {
            rate_div = 1;
          }
          const int64_t img_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(frame_ts.time_since_epoch()).count();
          int64_t now_ns = img_ns;
          if (now_ns <= 0) {
            now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
          }
          const int64_t period_ns = 1000000000ll * static_cast<int64_t>(rate_div) / static_cast<int64_t>(pace_fps);
          if (period_ns > 0) {
            if (pace_last_ns <= 0) {
              pace_credit = k_pace_unit;
              pace_last_ns = now_ns;
            } else if (now_ns > pace_last_ns) {
              const int64_t elapsed = now_ns - pace_last_ns;
              const double frames = static_cast<double>(elapsed) / static_cast<double>(period_ns);
              const int64_t add = frames >= 2.0 ? k_pace_cap : static_cast<int64_t>(frames * static_cast<double>(k_pace_unit));
              pace_credit = pace_credit > k_pace_cap - add ? k_pace_cap : pace_credit + add;
              pace_last_ns = now_ns;
            }
            if (pace_fps != pace_applied_fps || rate_div != pace_applied_div) {
              if (pace_credit < k_pace_unit) {
                pace_credit = k_pace_unit;
              }
              pace_applied_fps = pace_fps;
              pace_applied_div = rate_div;
            }
            // §PALVR-DIRECT：遊戲端標 REPEATED＝這次 Present 之前沒有新的遊戲幀（帕魯約每兩次 Present 才有一次 DLSS
            // Evaluate，另一次沒有動態向量，頭盔的補幀只能退回區塊比對）。兩個週期內送過新遊戲幀就不送這種，額度留給下一張
            // 新遊戲幀；太久沒有新遊戲幀時照送，畫面不會停。
            const bool repeated_skip = (desc.flags & PALVR_FRM_REPEATED) != 0 && img_ns > 0 && pace_last_real_ns > 0 &&
                                       img_ns - pace_last_real_ns < 2 * period_ns;
            if (pace_credit >= k_pace_unit && !repeated_skip) {
              pace_credit -= k_pace_unit;
              if (img_ns > 0) {
                ::video::vr_rate_pub_last_sent_ns.store(img_ns, std::memory_order_relaxed);
                if ((desc.flags & PALVR_FRM_REPEATED) == 0) {
                  pace_last_real_ns = img_ns;
                }
              }
            } else {
              // 尺寸不同不讀條碼。條碼要在來源貼圖上對像素，縮放後的顯示尺寸對不上格子。
              if (!ring.scale && vr::palvr::barcode_period() > 0 && desc.tex_idx < PALVR_TEX_COUNT && ring.tex[desc.tex_idx]) {
                vr::palvr::barcode_from_texture(device.get(), device_ctx.get(), ring.tex[desc.tex_idx].get(), desc);
              }
              signal_consumed(desc.fence_value);
              vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 0);
              ++paced_window;
              if (const auto r = keepalive(); r != capture_e::timeout) {
                return r;
              }
              continue;
            }
          }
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
      bool did_scale = false;
      {
        texture_fence_helper fence_helper(device_ctx4.get(), img);
        if (!fence_helper.arm()) {
          signal_consumed(desc.fence_value);
          return capture_e::error;
        }
        if (ring.scale) {
          // 先把共享 ring 複製到本機貼圖，再拿那張取樣。Draw 返回時 context 已還原（中間貼圖不再綁 RTV）。
          // 複製、Draw、Copy 到 capture 都在 fence_helper 裡面：離開 scope 才 Signal 擷取 fence，接著才 signal_consumed。
          // 編碼端 GPU Wait 的就是這個值。共享貼圖的 shader 讀取若一直不結束，這個 Signal 也不會到。
          if (!scale_pipe.src || !scale_pipe.src_srv) {
            signal_consumed(desc.fence_value);
            vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 1);
            return capture_e::reinit;
          }
          device_ctx->CopyResource(scale_pipe.src.get(), ring.tex[desc.tex_idx].get());
          if (!palvr_scale_draw(device_ctx.get(), scale_pipe, scale_pipe.src_srv.get(), static_cast<UINT>(width), static_cast<UINT>(height))) {
            signal_consumed(desc.fence_value);
            vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 1);
            return capture_e::reinit;
          }
          device_ctx->CopyResource(img->capture_texture.get(), scale_pipe.mid.get());
          did_scale = true;
          ++scaled_window;
        } else {
          device_ctx->CopyResource(img->capture_texture.get(), ring.tex[desc.tex_idx].get());
          if (vr::palvr::barcode_period() > 0) {
            vr::palvr::barcode_from_texture(device.get(), device_ctx.get(), ring.tex[desc.tex_idx].get(), desc);
          }
        }
      }
      signal_consumed(desc.fence_value);
      vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 1, skipped, 0, 0);
      // 擷取 fence 已經排進同一個 context。這裡 Map 會等那張 Draw 結束；結束了編碼端的 Wait 才等得到。
      // 只印一次。src 是共享 ring 的複本，mid 是拉到顯示尺寸之後的結果。
      if (did_scale && !scale_readback_done) {
        scale_readback_done = true;
        palvr_log_scale_readback(device.get(), device_ctx.get(), scale_pipe.src.get(), ring.tex_w, ring.tex_h, "src");
        palvr_log_scale_readback(device.get(), device_ctx.get(), scale_pipe.mid.get(), static_cast<UINT>(width), static_cast<UINT>(height), "mid");
      }
      img->blank = false;
      palvr_rawdump_step(device.get(), device_ctx.get(), img->capture_texture.get(), desc.frame_seq);

      ::video::vr_frame_meta_t meta {};
      // POSE_NONE 不複製對方的位移與旋轉。0x81 的四元數解不回「沒有姿態」，封包端看到 pose_none 會改走 short header。
      const bool pose_none = (desc.flags & PALVR_FRM_POSE_NONE) != 0;
      meta.pose_none = pose_none;
      if (!pose_none) {
        meta.valid = (desc.flags & PALVR_FRM_POSE_VALID) != 0;
        meta.echoSampleId = (desc.flags & PALVR_FRM_ECHO_MATCHED) != 0 ? desc.sample_id : 0;
        std::memcpy(meta.pos, desc.render_pos, sizeof meta.pos);
        std::memcpy(meta.rot, desc.render_rot, sizeof meta.rot);
        meta.flags = static_cast<uint8_t>(desc.flags & 0xFFu & ~PALVR_FRM_REPEATED);  // REPEATED 只給送出節拍用，不往頭盔傳
      }
      meta.layout_epoch = vr::palvr::published_layout_epoch();
      meta.space_epoch = static_cast<uint16_t>(desc.space_epoch);
      meta.frame_id = desc.frame_seq;
      meta.present_qpc = desc.present_ticks;
      meta.engine_frame_seq = desc.engine_frame_seq;
      attach_game_mv(meta, desc.engine_frame_seq, desc.present_ticks, desc.gpu_done_ticks);
      img_base->vr = meta;
      img_base->frame_timestamp = frame_ts;
      last_push_qpc_ = platf::qpc_counter();
      if (!push_captured_image_cb(std::move(img_base), true)) {
        return capture_e::ok;
      }
    }
  }

}  // namespace platf::dxgi
