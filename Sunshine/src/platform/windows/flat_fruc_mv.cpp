/**
 * @file src/platform/windows/flat_fruc_mv.cpp
 * @brief §FLAT-FRUC-SRV：server 端動態向量估計（見 flat_fruc_mv.h）。
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>

// platform includes
#include <d3d11.h>

// local includes
#include "cs_set.h"
#include "flat_fruc_mv.h"
#include "src/flat_fruc_gpu_policy.h"
#include "src/flat_mv_wire.h"
#include "src/logging.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::dxgi {

  namespace {
    template<class T>
    void rel(T *&p) {
      if (p) {
        p->Release();
        p = nullptr;
      }
    }

    struct alignas(16) cb_t {
      uint32_t srcSize[2];
      uint32_t dstSize[2];
      uint32_t gridSize[2];
      int32_t R3;
      int32_t level;
      float lam;
      float step;
      uint32_t linearIn;
      uint32_t flags;  // cs_refine：b0＝鄰格候選、b1＝上一層網格是一半大小
    };
    static_assert(sizeof(cb_t) == 48, "flat_mv cbuffer layout");

    bool make_tex(ID3D11Device *dev, int w, int h, DXGI_FORMAT fmt, bool srv, bool uav, ID3D11Texture2D **tex, ID3D11ShaderResourceView **s, ID3D11UnorderedAccessView **u) {
      D3D11_TEXTURE2D_DESC d {};
      d.Width = (UINT) std::max(1, w);
      d.Height = (UINT) std::max(1, h);
      d.MipLevels = 1;
      d.ArraySize = 1;
      d.Format = fmt;
      d.SampleDesc.Count = 1;
      d.Usage = D3D11_USAGE_DEFAULT;
      d.BindFlags = (srv ? D3D11_BIND_SHADER_RESOURCE : 0) | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
      if (FAILED(dev->CreateTexture2D(&d, nullptr, tex))) {
        return false;
      }
      if (srv && s && FAILED(dev->CreateShaderResourceView(*tex, nullptr, s))) {
        return false;
      }
      if (uav && u && FAILED(dev->CreateUnorderedAccessView(*tex, nullptr, u))) {
        return false;
      }
      return true;
    }
  }  // namespace

  flat_mv_estimator_t::~flat_mv_estimator_t() {
    release_sized();
    rel(cs_luma_);
    rel(cs_down_);
    rel(cs_search_);
    rel(cs_refine_);
    rel(cs_final_);
    rel(cs_pack_);
    rel(cb_);
    rel(samp_);
    for (int i = 0; i < 3; ++i) {
      rel(ts_disjoint_[i]);
      rel(ts_begin_[i]);
      rel(ts_end_[i]);
    }
  }

  void flat_mv_estimator_t::release_sized() {
    for (auto &l : lv_) {
      for (int i = 0; i < 2; ++i) {
        rel(l.uav[i]);
        rel(l.srv[i]);
        rel(l.tex[i]);
      }
      l.w = l.h = 0;
    }
    rel(half_uav_);
    rel(half_srv_);
    rel(half_tex_);
    for (int i = 0; i < 5; ++i) {
      rel(vec_uav_[i]);
      rel(vec_srv_[i]);
      rel(vec_tex_[i]);
    }
    rel(cost_uav_);
    rel(cost_tex_);
    rel(q_uav_);
    rel(q_tex_);
    rel(q_staging_);
    rel(cost_staging_);
    src_w_ = src_h_ = 0;
    have_prev_ = 0;
    layout_ = {};
  }

  void flat_mv_estimator_t::update_layout() {
    const int cell = 1 << cell_log2_;
    layout_ = flat_mv_layout::plan(src_w_, src_h_, gw_, gh_, cell, enc_w_, enc_h_, rotation_);
    if (!layout_.identity()) {
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] vector layout: capture "sv << src_w_ << 'x' << src_h_
                      << " -> encoded "sv << enc_w_ << 'x' << enc_h_
                      << ", pad "sv << layout_.pad_x << ',' << layout_.pad_y
                      << " cells of "sv << cell << " px, rotation "sv << layout_.rotation;
    }
  }

  void flat_mv_estimator_t::set_output(int enc_w, int enc_h, int rotation) {
    const int rot = (rotation >= 0 && rotation <= 3) ? rotation : 0;
    if (enc_w == enc_w_ && enc_h == enc_h_ && rot == rotation_) {
      return;
    }
    enc_w_ = enc_w;
    enc_h_ = enc_h;
    rotation_ = rot;
    if (src_w_ > 0 && src_h_ > 0) {
      update_layout();
    }
  }

  bool flat_mv_estimator_t::init(ID3D11Device *device, ID3D11DeviceContext *ctx) {
    dev_ = device;
    ctx_ = ctx;
    const auto t0 = std::chrono::steady_clock::now();
    const auto &shaders = flat_mv_shaders();
    cs_luma_ = shaders.create(dev_, "cs_luma");
    cs_down_ = shaders.create(dev_, "cs_down");
    cs_search_ = shaders.create(dev_, "cs_search");
    cs_refine_ = shaders.create(dev_, "cs_refine");
    cs_final_ = shaders.create(dev_, "cs_final");
    cs_pack_ = shaders.create(dev_, "cs_pack");
    if (!cs_luma_ || !cs_down_ || !cs_search_ || !cs_refine_ || !cs_final_ || !cs_pack_) {
      BOOST_LOG(error) << "[VIPLE-FRUC-SRV] server motion estimation unavailable (shader); the client switches to the full frame rate"sv;
      return false;
    }
    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = sizeof(cb_t);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev_->CreateBuffer(&bd, nullptr, &cb_))) {
      return false;
    }
    // §FLAT-MV-GATHER：winCost 的 GatherRed 用點取樣＋CLAMP，邊界行為與 clamp(p, 0, m) 再 Load 一致
    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxAnisotropy = 1;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(dev_->CreateSamplerState(&sd, &samp_))) {
      return false;
    }
    D3D11_QUERY_DESC qd {};
    for (int i = 0; i < 3; ++i) {
      qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
      dev_->CreateQuery(&qd, &ts_disjoint_[i]);
      qd.Query = D3D11_QUERY_TIMESTAMP;
      dev_->CreateQuery(&qd, &ts_begin_[i]);
      dev_->CreateQuery(&qd, &ts_end_[i]);
    }
    ok_ = true;
    stat_t0_ = std::chrono::steady_clock::now();
    const char *codec_name = codec_ == 2 ? "AV1" : (codec_ == 1 ? "HEVC" : "H.264");
    BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server motion estimation ready: codec="sv << codec_name
                    << " cell="sv << (1 << cell_log2_) << "px gpu="sv << (gpu_integrated_ ? "integrated" : "discrete")
                    << ", ready in "sv
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"sv;
    if (suspended_) {
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] client takes the full frame rate ("sv << fps_ << " fps, opened at "sv << open_fps_
                      << "): motion estimation paused"sv;
    }
    return true;
  }

  bool flat_mv_estimator_t::ensure_size(int src_w, int src_h) {
    if (src_w == src_w_ && src_h == src_h_ && lv_[0].tex[0]) {
      return true;
    }
    release_sized();
    if (src_w < 64 || src_h < 64) {
      return false;
    }
    // §FLAT-MV-HALF：各層與網格都從估計器吃的那張算起；輸出格數、標頭與向量單位照原始畫面，不變
    half_ = flat_fruc_gpu::half_input(gpu_integrated_, src_w, src_h);
    cell_log2_ = flat_fruc_gpu::cell_for_input(half_, cell_log2_);
    est_ = flat_fruc_gpu::plan_estimate(half_, src_w, src_h, cell_log2_);
    // §FLAT-MV-HALFPEL：小尺寸（縮圖級）不跑半格；其餘依每秒成本閘門，預設開
    halfpel_gate_.resize(flat_mv_halfpel::geometry_ok(half_, src_w, src_h));
    halfpel_frame_ = false;
    if (half_ && !make_tex(dev_, est_.w, est_.h, DXGI_FORMAT_R16_FLOAT, true, true, &half_tex_, &half_srv_, &half_uav_)) {
      release_sized();
      return false;
    }
    int w = est_.w / 2;
    int h = est_.h / 2;
    for (auto &l : lv_) {
      l.w = std::max(1, w);
      l.h = std::max(1, h);
      for (int i = 0; i < 2; ++i) {
        if (!make_tex(dev_, l.w, l.h, DXGI_FORMAT_R16_FLOAT, true, true, &l.tex[i], &l.srv[i], &l.uav[i])) {
          release_sized();
          return false;
        }
      }
      w = (w + 1) / 2;
      h = (h + 1) / 2;
    }
    g8w_ = est_.g8w;
    g8h_ = est_.g8h;
    gw_ = est_.gw;
    gh_ = est_.gh;
    g16w_ = est_.g16w;
    g16h_ = est_.g16h;
    for (int i = 0; i < 5; ++i) {
      if (!make_tex(dev_, i == 0 ? g16w_ : g8w_, i == 0 ? g16h_ : g8h_, DXGI_FORMAT_R32G32_FLOAT, true, true, &vec_tex_[i], &vec_srv_[i], &vec_uav_[i])) {
        release_sized();
        return false;
      }
    }
    if (!make_tex(dev_, g8w_, g8h_, DXGI_FORMAT_R32_FLOAT, false, true, &cost_tex_, nullptr, &cost_uav_) ||
        !make_tex(dev_, gw_, gh_, DXGI_FORMAT_R16G16_SINT, false, true, &q_tex_, nullptr, &q_uav_)) {
      release_sized();
      return false;
    }
    D3D11_TEXTURE2D_DESC sd {};
    q_tex_->GetDesc(&sd);
    sd.BindFlags = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &q_staging_))) {
      release_sized();
      return false;
    }
    // §FLAT-FRUC-SRV-AUTO：殘差（R32_FLOAT）也要讀回來算信心
    D3D11_TEXTURE2D_DESC cd {};
    cost_tex_->GetDesc(&cd);
    cd.BindFlags = 0;
    cd.Usage = D3D11_USAGE_STAGING;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev_->CreateTexture2D(&cd, nullptr, &cost_staging_))) {
      release_sized();
      return false;
    }
    src_w_ = src_w;
    src_h_ = src_h;
    have_prev_ = 0;
    update_layout();
    BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server motion field "sv << src_w << 'x' << src_h << " -> grid "sv << gw_ << 'x' << gh_
                    << " (cell "sv << (1 << cell_log2_) << " px, search 1/8 grid "sv << g8w_ << 'x' << g8h_
                    << (half_ ? ", from a half-size picture)"sv : ")"sv);
    return true;
  }

  void flat_mv_estimator_t::run(ID3D11ShaderResourceView *capture_srv, int src_w, int src_h, bool linear_in) {
    if (!ok_ || !capture_srv || suspended_ || auto_off_) {
      return;
    }
    if (!ensure_size(src_w, src_h)) {
      return;
    }
    const int c = cur_;
    const int p = 1 - c;
    // §FLAT-MV-HALFPEL：每秒成本窗口更新後決定這一張是否跑半格候選；量化步距跟著換
    halfpel_frame_ = halfpel_gate_.enabled();
    const float frame_step = flat_mv_halfpel::quant_step(half_, halfpel_frame_);
    auto set_cb = [&](uint32_t dw, uint32_t dh, uint32_t gw, uint32_t gh, int level, uint32_t flags = 0) {
      D3D11_MAPPED_SUBRESOURCE m {};
      if (FAILED(ctx_->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        return false;
      }
      cb_t cb {};
      cb.srcSize[0] = (uint32_t) src_w_;
      cb.srcSize[1] = (uint32_t) src_h_;
      cb.dstSize[0] = dw;
      cb.dstSize[1] = dh;
      cb.gridSize[0] = gw;
      cb.gridSize[1] = gh;
      cb.R3 = 8;
      cb.level = level;
      cb.lam = 0.0015f;
      cb.step = frame_step;
      cb.linearIn = linear_in ? 1u : 0u;
      cb.flags = flags;
      std::memcpy(m.pData, &cb, sizeof(cb));
      ctx_->Unmap(cb_, 0);
      return true;
    };
    ID3D11ShaderResourceView *null_srv[3] = {};
    ID3D11UnorderedAccessView *null_uav[2] = {};
    ID3D11SamplerState *null_samp[1] = {};
    auto dispatch = [&](ID3D11ComputeShader *cs, ID3D11ShaderResourceView *const *srvs, UINT nsrv, ID3D11UnorderedAccessView *const *uavs, UINT nuav, UINT gx, UINT gy) {
      ctx_->CSSetShader(cs, nullptr, 0);
      ctx_->CSSetConstantBuffers(0, 1, &cb_);
      ctx_->CSSetSamplers(0, 1, &samp_);
      ctx_->CSSetShaderResources(0, nsrv, srvs);
      ctx_->CSSetUnorderedAccessViews(0, nuav, uavs, nullptr);
      ctx_->Dispatch(gx, gy, 1);
      ctx_->CSSetShaderResources(0, 3, null_srv);
      ctx_->CSSetUnorderedAccessViews(0, 2, null_uav, nullptr);
      ctx_->CSSetSamplers(0, 1, null_samp);
    };
    auto groups = [](int n) {
      return (UINT) ((n + 7) / 8);
    };

    const int slot = ts_slot_;
    const bool timed = ts_disjoint_[slot] && ts_pending_[slot] == 0;
    if (timed) {
      ctx_->Begin(ts_disjoint_[slot]);
      ctx_->End(ts_begin_[slot]);
    }

    // 亮度金字塔（這一張）。cs_luma 本身就把擷取畫面縮一半；half_ 時那張當成估計器的原圖，再縮一次才是 L1
    const int luma_w = half_ ? est_.w : lv_[0].w;
    const int luma_h = half_ ? est_.h : lv_[0].h;
    if (!set_cb(luma_w, luma_h, 0, 0, 0)) {
      return;
    }
    {
      ID3D11ShaderResourceView *s[] = {capture_srv};
      ID3D11UnorderedAccessView *u[] = {half_ ? half_uav_ : lv_[0].uav[c]};
      dispatch(cs_luma_, s, 1, u, 1, groups(luma_w), groups(luma_h));
    }
    if (half_) {
      set_cb(lv_[0].w, lv_[0].h, 0, 0, 0);
      ID3D11ShaderResourceView *s[] = {half_srv_};
      ID3D11UnorderedAccessView *u[] = {lv_[0].uav[c]};
      dispatch(cs_down_, s, 1, u, 1, groups(lv_[0].w), groups(lv_[0].h));
    }
    for (int l = 1; l < 4; ++l) {
      set_cb(lv_[l].w, lv_[l].h, 0, 0, 0);
      ID3D11ShaderResourceView *s[] = {lv_[l - 1].srv[c]};
      ID3D11UnorderedAccessView *u[] = {lv_[l].uav[c]};
      dispatch(cs_down_, s, 1, u, 1, groups(lv_[l].w), groups(lv_[l].h));
    }

    const bool had_prev = have_prev_ != 0;
    if (had_prev) {
      // L4 窮舉（1/16 網格）
      set_cb(0, 0, g16w_, g16h_, 4, flat_fruc_gpu::search_columns(gpu_integrated_));
      {
        ID3D11ShaderResourceView *s[] = {lv_[3].srv[c], lv_[3].srv[p]};
        ID3D11UnorderedAccessView *u[] = {vec_uav_[0]};
        dispatch(cs_search_, s, 2, u, 1, groups(g16w_), groups(g16h_));
      }
      // L3、L2 帶鄰格細化；L1 只在附近（1/8 網格）
      set_cb(0, 0, g8w_, g8h_, 3, 3u);
      {
        ID3D11ShaderResourceView *s[] = {lv_[2].srv[c], lv_[2].srv[p], vec_srv_[0]};
        ID3D11UnorderedAccessView *u[] = {vec_uav_[1], cost_uav_};
        dispatch(cs_refine_, s, 3, u, 2, groups(g8w_), groups(g8h_));
      }
      set_cb(0, 0, g8w_, g8h_, 2, 1u);
      {
        ID3D11ShaderResourceView *s[] = {lv_[1].srv[c], lv_[1].srv[p], vec_srv_[1]};
        ID3D11UnorderedAccessView *u[] = {vec_uav_[2], cost_uav_};
        dispatch(cs_refine_, s, 3, u, 2, groups(g8w_), groups(g8h_));
      }
      set_cb(0, 0, g8w_, g8h_, 1, 0u);
      {
        ID3D11ShaderResourceView *s[] = {lv_[0].srv[c], lv_[0].srv[p], vec_srv_[2]};
        ID3D11UnorderedAccessView *u[] = {vec_uav_[3], cost_uav_};
        dispatch(cs_refine_, s, 3, u, 2, groups(g8w_), groups(g8h_));
      }
      // 次像素（§FLAT-MV-HALFPEL：flags b2 時順便試周圍半格候選）
      {
        set_cb(0, 0, g8w_, g8h_, 1, halfpel_frame_ ? flat_mv_halfpel::k_flag_halfpel : 0u);
        ID3D11ShaderResourceView *s[] = {lv_[0].srv[c], lv_[0].srv[p], vec_srv_[3]};
        ID3D11UnorderedAccessView *u[] = {vec_uav_[4]};
        dispatch(cs_final_, s, 3, u, 1, groups(g8w_), groups(g8h_));
      }
      // 中位數＋併格＋鄰格重評分＋量化。t0／t1 是 L1 亮度，重評分要讀。
      set_cb(g8w_, g8h_, gw_, gh_, est_.pack_k);
      {
        ID3D11ShaderResourceView *s[] = {lv_[0].srv[c], lv_[0].srv[p], vec_srv_[4]};
        ID3D11UnorderedAccessView *u[] = {q_uav_};
        dispatch(cs_pack_, s, 3, u, 1, groups(gw_), groups(gh_));
      }
      ctx_->CopyResource(q_staging_, q_tex_);
      if (cost_staging_) {
        ctx_->CopyResource(cost_staging_, cost_tex_);
      }
    }

    if (timed) {
      ctx_->End(ts_end_[slot]);
      ctx_->End(ts_disjoint_[slot]);
      ts_pending_[slot] = 1;
      ts_slot_ = (slot + 1) % 3;
    }

    fresh_ = true;
    fresh_reset_ = !had_prev;
    have_prev_ = 1;
    cur_ = p;
  }

  void flat_mv_estimator_t::emit_host_off(std::vector<uint8_t> &nal) {
    flat_mv_wire::header_t h {};
    h.version = flat_mv_wire::k_version;
    h.flags = flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_host_off;
    h.cell_log2 = (uint8_t) cell_log2_;
    h.step_q3 = 8;
    h.grid_w = (uint16_t) std::max(1, layout_.grid_w > 0 ? layout_.grid_w : gw_);
    h.grid_h = (uint16_t) std::max(1, layout_.grid_h > 0 ? layout_.grid_h : gh_);
    h.src_w = (uint16_t) std::max(1, layout_.src_w > 0 ? layout_.src_w : src_w_);
    h.src_h = (uint16_t) std::max(1, layout_.src_h > 0 ? layout_.src_h : src_h_);
    body_.clear();
    flat_mv_wire::encode(h, nullptr, nullptr, body_);
    flat_mv_wire::status_t st {};
    st.gpu_ms_x100 = (uint16_t) std::clamp(auto_gpu_ms_ * 100.0, 0.0, 65535.0);
    st.cpu_ms_x100 = (uint16_t) std::clamp(auto_cpu_ms_ * 100.0, 0.0, 65535.0);
    st.budget_ms_x100 = (uint16_t) std::clamp(auto_budget_ms_ * 100.0, 0.0, 65535.0);
    st.load_pct = (uint8_t) std::clamp(auto_load_pct_, 0, 255);
    st.reason = auto_reason_;
    flat_mv_wire::append_status(body_, st);
    flat_mv_wire::wrap_sei(codec_, body_, nal);
    ++st_static_;
  }

  void flat_mv_estimator_t::set_auto_off(uint8_t reason, double gpu_ms, double cpu_ms, double budget_ms, int load_pct) {
    auto_off_ = true;
    auto_reason_ = reason;
    auto_gpu_ms_ = gpu_ms;
    auto_cpu_ms_ = cpu_ms;
    auto_budget_ms_ = budget_ms;
    auto_load_pct_ = load_pct;
    // §FRUC-SRV-AUTO-SPLIT：退避照規格 60／180／300 秒（原本 60·2^n＝60／120／240），穩定 60 秒才歸零
    const int delay_s = (int) mon_.on_disable();
    auto_retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(delay_s);
    // §FRUC-SRV-HOPELESS：記在行程裡，同一個尺寸與幀率的下一場直接從停用開始，不再每場重測一次
    if (src_w_ > 0 && src_h_ > 0) {
      fruc_srv_auto::memory_entry_t e;
      e.retries = mon_.retries;
      e.severe = mon_.last_severe;
      e.retry_at = auto_retry_at_;
      e.gpu_ms = gpu_ms;
      e.cpu_ms = cpu_ms;
      e.budget_ms = budget_ms;
      e.load_pct = load_pct;
      fruc_srv_auto::session_memory().remember({src_w_, src_h_, fps_, gpu_integrated_}, e);
    }
    BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] server auto-disabled: vector work "sv << (int) (cpu_ms + gpu_ms)
                       << " ms/frame (gpu="sv << gpu_ms << " cpu="sv << cpu_ms << ", budget="sv << budget_ms
                       << ", load="sv << load_pct << "%, gpuType="sv << (gpu_integrated_ ? "integrated" : "discrete")
                       << ", reason="sv << (reason == flat_mv_wire::k_host_off_reason_fps ? "fps" : "cost")
                       << ", streak="sv << mon_.retries << ", severe="sv << (mon_.last_severe ? 1 : 0)
                       << "); the client switches to the full frame rate, retry in "sv << delay_s << " s"sv;
  }

  void flat_mv_estimator_t::reset_window() {
    mon_cost_sum_ = mon_interval_sum_ = 0;
    mon_cost_n_ = mon_interval_n_ = 0;
    mon_costs_.clear();
    mon_t0_ = std::chrono::steady_clock::now();
  }

  /// 從靜止重新開始：上一張的亮度與向量都不再可信（停用或停算一段時間之後）
  void flat_mv_estimator_t::restart_field() {
    have_prev_ = 0;
    fresh_ = false;
    prev_gw_ = prev_gh_ = 0;
    prev_qx_.clear();
    prev_qy_.clear();
    // §FLAT-MV-HALFPEL：停用後重來先不跑半格，等新量到的低負載窗口再開
    halfpel_gate_.force_time_off();
    halfpel_frame_ = false;
  }

  void flat_mv_estimator_t::set_fps(int fps) {
    if (fps <= 0 || fps == fps_) {
      return;
    }
    const double old_budget = fruc_srv_auto::budget_ms(fps_);
    const int old_fps = fps_;
    fps_ = fps;
    // 舊幀率量到的這一秒（與出幀間隔）不能拿新預算判斷：窗口清掉、重新暖機。退避級數不動
    reset_window();
    mon_.on_rate_change();
    have_last_take_ = false;
    // §FRUC-SRV-FULL-RATE：停算期間 auto_off_ 與重試時間原封不動——回來時還沒等滿就照樣回 host_off，等滿了才重量
    const bool was_suspended = suspended_;
    suspended_ = fruc_srv_auto::full_rate_suspend(open_fps_, fps_);
    if (suspended_) {
      if (!was_suspended) {
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] client takes the full frame rate ("sv << fps << " fps, opened at "sv << open_fps_
                        << "): motion estimation paused"sv;
      }
      return;
    }
    if (was_suspended) {
      restart_field();  // 上一張是停算之前的畫面，不能拿來比
      reset_stats();
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] client back to "sv << fps << " fps: motion estimation resumed"sv;
      return;
    }
    BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server frame rate changed "sv << old_fps << " -> "sv << fps
                    << " fps: vector budget "sv << old_budget << " -> "sv << fruc_srv_auto::budget_ms(fps) << " ms, measuring again"sv;
  }

  void flat_mv_estimator_t::monitor_after_take(double pack_ms, double wait_ms, double interval_ms) {
    const auto now = std::chrono::steady_clock::now();
    if (mon_t0_.time_since_epoch().count() == 0) {
      mon_t0_ = now;
    }
    const double budget = fruc_srv_auto::budget_ms(fps_);
    const double cost = fruc_srv_auto::frame_cost_ms(pack_ms, wait_ms, latest_gpu_ms_);
    mon_cost_sum_ += cost;
    mon_costs_.push_back((float) cost);
    ++mon_cost_n_;
    if (interval_ms > 0.0 && interval_ms < 10000.0) {
      mon_interval_sum_ += interval_ms;
      ++mon_interval_n_;
    }
    if (std::chrono::duration<double>(now - mon_t0_).count() < 1.0 || mon_cost_n_ == 0) {
      return;
    }
    fruc_srv_auto::window_t w;
    w.avg_cost_ms = mon_cost_sum_ / (double) mon_cost_n_;
    w.have_interval = mon_interval_n_ > 0;
    w.avg_interval_ms = w.have_interval ? mon_interval_sum_ / (double) mon_interval_n_ : budget;
    w.budget_ms = budget;
    const double avg_cost = w.avg_cost_ms;
    const double avg_int = w.avg_interval_ms;
    // §FLAT-MV-HALFPEL：成本靠近自動停用門檻前先跳過半格（門檻較 auto-off 的 40% 低）
    halfpel_gate_.observe_window(avg_cost, budget);
    std::vector<float> costs = mon_costs_;
    std::nth_element(costs.begin(), costs.begin() + (size_t) (costs.size() * 0.95), costs.end());
    const double p95_cost = costs[(size_t) (costs.size() * 0.95) < costs.size() ? (size_t) (costs.size() * 0.95) : costs.size() - 1];
    const int load_pct = (int) std::lround(avg_cost * 100.0 / budget);
    // §FLAT-FRUC-SRV-IGPU：內顯成本超標先加粗一級再觀察（16→32→64 px），不要一開始就停用；獨顯不會走 coarsen
    // §FRUC-SRV-AUTO-SPLIT：成本超標與來源慢分開計數、分開 log；停用只看成本（fruc_srv_auto_off.h）
    const auto step = mon_.on_window(w, flat_fruc_gpu::can_coarsen(gpu_integrated_, cell_log2_));
    if (step.log_source) {
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] capture source slower than target for "sv << mon_.source_slow_secs
                      << " s: frame_interval="sv << avg_int << " ms budget="sv << budget << " ms (cost avg="sv << avg_cost
                      << " ms load="sv << load_pct << "%); not the vector work, "sv
                      << (fruc_srv_auto::k_source_slow_disables ? "counted toward auto-disable"sv : "not counted toward auto-disable"sv);
    }
    if (step.action == fruc_srv_auto::action_e::coarsen) {
      const int before_log2 = cell_log2_;
      cell_log2_ = flat_fruc_gpu::coarser(cell_log2_);
      release_sized();
      prev_qx_.clear();
      prev_qy_.clear();
      prev_gw_ = prev_gh_ = 0;
      BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] integrated GPU: vector work over budget for "sv << (1 << before_log2)
                         << " px cells (cost avg="sv << avg_cost << " ms p95="sv << p95_cost
                         << " budget="sv << budget << " ms load="sv << load_pct << "%); coarsening to "sv
                         << (1 << cell_log2_) << " px before disabling"sv;
    } else {
      if (step.log_cost) {
        BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] server vector work over budget for "sv << mon_.cost_bad_secs
                           << " s: cost avg="sv << avg_cost << " ms p95="sv << p95_cost << " budget="sv << budget
                           << " ms load="sv << load_pct << "% frame_interval="sv << avg_int << " ms"sv;
      }
      if (step.action == fruc_srv_auto::action_e::disable) {
        set_auto_off(step.verdict.cost_over ? flat_mv_wire::k_host_off_reason_cost : flat_mv_wire::k_host_off_reason_fps,
                     latest_gpu_ms_, avg_cost - latest_gpu_ms_, budget, load_pct);
      }
      if (step.stable_reset) {
        fruc_srv_auto::session_memory().forget({src_w_, src_h_, fps_, gpu_integrated_});
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server vector work stable again for 60 s (cost avg="sv << avg_cost
                        << " ms budget="sv << budget << " ms load="sv << load_pct << "%)"sv;
      }
    }
    mon_t0_ = now;
    mon_cost_sum_ = mon_interval_sum_ = 0;
    mon_cost_n_ = mon_interval_n_ = 0;
    mon_costs_.clear();
  }

  bool flat_mv_estimator_t::take(std::vector<uint8_t> &nal) {
    if (!ok_ || suspended_ || src_w_ == 0) {
      return false;
    }
    const auto t0 = std::chrono::steady_clock::now();
    // §REVIEW-1203 #5：「出幀間隔」只算連續兩張都是新畫面的間隔；重複幀（畫面靜止、內容幀率低於場次幀率）
    // 與它前後的等待都不算。事件驅動擷取的節拍由內容決定，間隔量不出主機快慢，完全不用這個條件，只看成本。
    // 與 Linux flat_fruc_mv_vk.cpp 的 take() 行為一致。
    const bool fresh_now = fresh_;
    const double interval_ms = (have_last_take_ && last_take_fresh_ && fresh_now && !content_paced_) ?
                                 std::chrono::duration<double, std::milli>(t0 - last_take_).count() :
                                 0.0;
    last_take_ = t0;
    last_take_fresh_ = fresh_now;
    have_last_take_ = true;

    // §FRUC-SRV-HOPELESS：這個尺寸與幀率之前在這個行程裡被停用過＝接著那一次的等待，不重新拖一段低幀率去量
    if (!mem_checked_ && src_w_ > 0 && src_h_ > 0) {
      mem_checked_ = true;
      const auto st = fruc_srv_auto::session_memory().lookup({src_w_, src_h_, fps_, gpu_integrated_}, t0);
      if (st.known) {
        mon_.restore(st.entry.retries, st.entry.severe);
        if (st.start_off) {
          auto_off_ = true;
          auto_reason_ = flat_mv_wire::k_host_off_reason_cost;
          auto_gpu_ms_ = st.entry.gpu_ms;
          auto_cpu_ms_ = st.entry.cpu_ms;
          auto_budget_ms_ = st.entry.budget_ms;
          auto_load_pct_ = st.entry.load_pct;
          auto_retry_at_ = st.entry.retry_at;
        }
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] earlier session on this host was over budget at "sv << src_w_ << 'x' << src_h_ << '@' << fps_
                        << " (load="sv << st.entry.load_pct << "%, streak="sv << st.entry.retries << ", severe="sv << (st.entry.severe ? 1 : 0)
                        << "): "sv << (st.start_off ? "starting with vector work off, retry in "sv : "measuring again with the short probe, overdue by "sv)
                        << std::abs(std::chrono::duration_cast<std::chrono::seconds>(st.entry.retry_at - t0).count()) << " s"sv;
      }
    }

    if (auto_off_) {
      if (t0 < auto_retry_at_) {
        emit_host_off(nal);
        ++st_frames_;
        st_bytes_ += nal.size();
        log_stats();
        return true;
      }
      // 條件解除後再試：清掉上一張、從靜止重新開始，避免拿 60 秒前的向量去補
      auto_off_ = false;
      restart_field();
      mon_.on_reenable();
      mon_cost_sum_ = mon_interval_sum_ = 0;
      mon_cost_n_ = mon_interval_n_ = 0;
      mon_costs_.clear();
      mon_t0_ = t0;
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server re-enabling vector work (retry #"sv << mon_.retries
                      << "): measuring again"sv;
    }

    // 診斷用：模擬慢主機（0＝關閉；secs>0＝只在前 N 秒）。不影響正常的成本量測路徑。
    if (test_delay_ms_ > 0 && (test_delay_secs_ <= 0 || t0 < test_delay_until_)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(test_delay_ms_));
    }

    flat_mv_wire::header_t h {};
    h.version = flat_mv_wire::k_version;
    h.cell_log2 = (uint8_t) cell_log2_;
    h.step_q3 = flat_mv_halfpel::step_q3(halfpel_frame_);
    h.grid_w = (uint16_t) (layout_.grid_w > 0 ? layout_.grid_w : gw_);
    h.grid_h = (uint16_t) (layout_.grid_h > 0 ? layout_.grid_h : gh_);
    h.src_w = (uint16_t) (layout_.src_w > 0 ? layout_.src_w : src_w_);
    h.src_h = (uint16_t) (layout_.src_h > 0 ? layout_.src_h : src_h_);
    bool have_field = false;
    double wait_ms = 0;  // Map 等 GPU 做完的時間（§FLAT-MV-OVERLAP 後 take 可能在向量還沒算完時呼叫）
    if (!fresh_) {
      h.flags = flat_mv_wire::k_flag_static;
      ++st_static_;
    } else if (fresh_reset_) {
      h.flags = flat_mv_wire::k_flag_reset;
    } else {
      D3D11_MAPPED_SUBRESOURCE m {};
      const auto tw = std::chrono::steady_clock::now();
      const HRESULT map_hr = ctx_->Map(q_staging_, 0, D3D11_MAP_READ, 0, &m);
      wait_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw).count();
      if (SUCCEEDED(map_hr)) {
        qx_.resize((size_t) gw_ * gh_);
        qy_.resize((size_t) gw_ * gh_);
        size_t zeros = 0;
        double speed = 0;
        for (int y = 0; y < gh_; ++y) {
          const int16_t *row = reinterpret_cast<const int16_t *>(static_cast<const uint8_t *>(m.pData) + (size_t) y * m.RowPitch);
          for (int x = 0; x < gw_; ++x) {
            qx_[(size_t) y * gw_ + x] = row[2 * x];
            qy_[(size_t) y * gw_ + x] = row[2 * x + 1];
            zeros += (row[2 * x] == 0 && row[2 * x + 1] == 0) ? 1 : 0;
            speed += std::abs((double) row[2 * x]) + std::abs((double) row[2 * x + 1]);
          }
        }
        ctx_->Unmap(q_staging_, 0);
        st_zero_ += (double) zeros / (double) std::max(1, gw_ * gh_);
        have_field = true;

        // 信心：殘差（L1 最佳位移的平均亮度差）＋向量時間差。取樣 1/4 格，成本可忽略。
        float mean_resid = 0.0f;
        float low_ratio = 0.0f;
        if (cost_staging_) {
          D3D11_MAPPED_SUBRESOURCE cm {};
          if (SUCCEEDED(ctx_->Map(cost_staging_, 0, D3D11_MAP_READ, 0, &cm))) {
            double sum = 0.0;
            size_t n = 0, low = 0;
            for (int y = 0; y < g8h_; y += 2) {
              const float *row = reinterpret_cast<const float *>(static_cast<const uint8_t *>(cm.pData) + (size_t) y * cm.RowPitch);
              for (int x = 0; x < g8w_; x += 2) {
                const float v = row[x];
                sum += v;
                if (v > 0.05f) {
                  ++low;
                }
                ++n;
              }
            }
            ctx_->Unmap(cost_staging_, 0);
            if (n) {
              mean_resid = (float) (sum / (double) n);
              low_ratio = (float) low / (float) n;
            }
          }
        }
        // speed 累計的是量化值；半格時一單位是 0.5 像素，門檻（每張幾像素）要換回像素才不會變嚴
        const float mean_speed = (float) (speed / (double) std::max(1, gw_ * gh_ * 2)) * (static_cast<float>(h.step_q3) / 8.0f);
        const float tdelta = flat_mv_wire::temporal_delta(qx_.data(), qy_.data(), gw_, gh_,
                                                          prev_qx_.data(), prev_qy_.data(), prev_gw_, prev_gh_);
        if (flat_mv_wire::low_confidence(mean_resid, low_ratio, mean_speed, tdelta)) {
          h.flags |= flat_mv_wire::k_flag_low_confidence;
          ++st_low_conf_;
        }

        st_resid_ += mean_resid;
        prev_qx_ = qx_;
        prev_qy_ = qy_;
        prev_gw_ = gw_;
        prev_gh_ = gh_;
      } else {
        h.flags = flat_mv_wire::k_flag_reset;
      }
    }
    fresh_ = false;
    const int16_t *enc_qx = nullptr;
    const int16_t *enc_qy = nullptr;
    if (have_field) {
      if (layout_.identity()) {
        enc_qx = qx_.data();
        enc_qy = qy_.data();
      } else {
        flat_mv_layout::apply(layout_, qx_.data(), qy_.data(), gw_, gh_, out_qx_, out_qy_);
        enc_qx = out_qx_.data();
        enc_qy = out_qy_.data();
      }
    }
    flat_mv_wire::encode(h, enc_qx, enc_qy, body_);
    flat_mv_wire::wrap_sei(codec_, body_, nal);

    // GPU 時間：讀兩格之前的（不等）
    for (int i = 0; i < 3; ++i) {
      if (!ts_pending_[i]) {
        continue;
      }
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj {};
      if (ctx_->GetData(ts_disjoint_[i], &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        continue;
      }
      UINT64 b = 0, e = 0;
      if (ctx_->GetData(ts_begin_[i], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
          ctx_->GetData(ts_end_[i], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency > 0 && e >= b) {
        const double gpu_ms = (double) (e - b) * 1000.0 / (double) dj.Frequency;
        st_gpu_ms_ += gpu_ms;
        latest_gpu_ms_ = gpu_ms;
        ++st_gpu_n_;
      }
      ts_pending_[i] = 0;
    }

    ++st_frames_;
    ++stat_frames_;
    st_bytes_ += nal.size();
    const double cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    st_cpu_ms_ += cpu_ms;
    st_wait_ms_ += wait_ms;
    monitor_after_take(cpu_ms - wait_ms, wait_ms, interval_ms);
    log_stats();
    return true;
  }

  void flat_mv_estimator_t::log_stats() {
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - stat_t0_).count();
    if (secs < 10.0 || st_frames_ == 0 ||
        !fruc_srv_auto::stats_line_due(secs, !stat_logged_, auto_off_, st_cpu_ms_ / st_frames_, fruc_srv_auto::budget_ms(fps_))) {
      return;
    }
    stat_logged_ = true;
    const uint32_t moving = st_frames_ - st_static_;
    BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server "sv << std::lround(secs) << "s: frames="sv << st_frames_ << " static="sv << st_static_
                    << " kbps="sv << (int) (st_bytes_ * 8.0 / 1000.0 / secs)
                    << " bytes/frame="sv << (int) (st_bytes_ / st_frames_)
                    << " gpu_ms="sv << (st_gpu_n_ ? st_gpu_ms_ / st_gpu_n_ : 0.0)
                    << " cpu_ms="sv << st_cpu_ms_ / st_frames_
                    << " wait_ms="sv << st_wait_ms_ / st_frames_  // §FLAT-MV-OVERLAP：cpu_ms 裡等 GPU 的部分（成本只算一次 GPU）
                    << " zero_cells="sv << (moving ? (int) (100.0 * st_zero_ / moving) : 0) << '%'
                    << " low_conf="sv << (moving ? (int) (100.0 * st_low_conf_ / moving) : 0) << '%'
                    << " resid="sv << (moving ? st_resid_ / moving : 0.0)
                    << " budget_ms="sv << (1000.0 / (double) std::max(1, fps_))
                    << " auto_off="sv << (auto_off_ ? 1 : 0)
                    << " grid="sv << gw_ << 'x' << gh_
                    << " halfpel="sv << (!halfpel_gate_.geometry ? "skip"sv : (halfpel_gate_.enabled() ? "on"sv : "off"sv));
    reset_stats();
  }

  void flat_mv_estimator_t::reset_stats() {
    stat_t0_ = std::chrono::steady_clock::now();
    st_frames_ = st_static_ = 0;
    st_bytes_ = 0;
    st_gpu_ms_ = st_cpu_ms_ = st_zero_ = st_wait_ms_ = 0;
    st_gpu_n_ = 0;
    st_low_conf_ = 0;
    st_resid_ = 0;
  }

}  // namespace platf::dxgi
