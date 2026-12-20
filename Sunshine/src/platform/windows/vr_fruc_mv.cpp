/**
 * @file src/platform/windows/vr_fruc_mv.cpp
 * @brief §VR-FRUC-SRV：VR server 協力向量計算實作（Windows D3D11 compute + vr_mv_codec）。
 */

#include "vr_fruc_mv.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

#include "src/logging.h"
#include "src/platform/windows/cs_set.h"
#include "src/vr/vr_game_mv_job.h"
#include "src/vr/vr_mv_codec.h"

namespace platf::dxgi {
  namespace {
    template <typename T>
    void safe_release(T *&p) noexcept {
      if (p) {
        p->Release();
        p = nullptr;
      }
    }

    bool create_vr_cs(ID3D11Device *dev, const char *entry, ID3D11ComputeShader *&out) {
      out = vr_mv_shaders().create(dev, entry);
      return out != nullptr;
    }

    bool make_r_tex(
      ID3D11Device *dev,
      uint32_t w,
      uint32_t h,
      DXGI_FORMAT fmt,
      ID3D11Texture2D *&tex,
      ID3D11ShaderResourceView *&srv,
      ID3D11UnorderedAccessView *&uav
    ) {
      safe_release(tex);
      safe_release(srv);
      safe_release(uav);
      D3D11_TEXTURE2D_DESC td {};
      td.Width = w;
      td.Height = h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = fmt;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) {
        return false;
      }
      if (FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) {
        return false;
      }
      if (FAILED(dev->CreateUnorderedAccessView(tex, nullptr, &uav))) {
        return false;
      }
      return true;
    }

    constexpr uint32_t div_ceil_16(uint32_t v) noexcept {
      return (v + 15u) / 16u;
    }
  }  // namespace

  bool vr_mv_estimator_t::is_low_confidence_frame(
    uint32_t total_cells,
    uint32_t active_cells,
    uint32_t low_conf_cells,
    uint32_t sum_resid_q8,
    uint32_t sum_speed_q8
  ) noexcept {
    // 近靜止畫面避免零星雜訊誤觸整幀退回（1/16 約 16,200 格時為 24；1/8 約 64,800 格時為 96）
    const uint32_t min_active = std::max<uint32_t>(24u, total_cells / 675u);
    if (active_cells < min_active) {
      return false;
    }
    const double low_ratio = static_cast<double>(low_conf_cells) / static_cast<double>(active_cells);
    const double avg_resid = static_cast<double>(sum_resid_q8) / (256.0 * static_cast<double>(active_cells));
    const double avg_speed = static_cast<double>(sum_speed_q8) / (256.0 * static_cast<double>(active_cells));
    return low_ratio >= 0.35 || (avg_resid >= 0.06 && avg_speed >= 3.0);
  }

  double vr_mv_estimator_t::retry_cooldown_secs(int fail_streak) noexcept {
    if (fail_streak <= 1) {
      return 60.0;
    }
    if (fail_streak == 2) {
      return 180.0;
    }
    return 300.0;
  }

  void vr_mv_estimator_t::configure(const vr_mv_session_cfg_t &cfg) {
    cfg_ = cfg;
  }

  bool vr_mv_estimator_t::init(ID3D11Device *dev, ID3D11DeviceContext *ctx) {
    shutdown();
    if (!dev || !ctx || cfg_.mode <= 0) {
      return false;
    }
    dev_ = dev;
    ctx_ = ctx;

    if (!create_vr_cs(dev_, "cs_luma_down4", cs_luma_down4_) ||
        !create_vr_cs(dev_, "cs_down2", cs_down2_) ||
        !create_vr_cs(dev_, "cs_search_l4", cs_search_l4_) ||
        !create_vr_cs(dev_, "cs_refine_l3", cs_refine_l3_) ||
        !create_vr_cs(dev_, "cs_filter_pack", cs_filter_pack_) ||
        !create_vr_cs(dev_, "cs_filter_pack_l3", cs_filter_pack_l3_)) {
      shutdown();
      return false;
    }

    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(dev_->CreateSamplerState(&sd, &samp_linear_))) {
      shutdown();
      return false;
    }

    D3D11_BUFFER_DESC bd {};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = sizeof(cb_t);
    if (FAILED(dev_->CreateBuffer(&bd, nullptr, &cb_))) {
      shutdown();
      return false;
    }
    bd.ByteWidth = sizeof(down2_cb_t);
    if (FAILED(dev_->CreateBuffer(&bd, nullptr, &down2_cb_))) {
      shutdown();
      return false;
    }

    D3D11_BUFFER_DESC sb {};
    sb.ByteWidth = 4u * sizeof(uint32_t);
    sb.Usage = D3D11_USAGE_DEFAULT;
    sb.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sb.StructureByteStride = sizeof(uint32_t);
    if (FAILED(dev_->CreateBuffer(&sb, nullptr, &stat_buf_))) {
      shutdown();
      return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd {};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.NumElements = 4u;
    if (FAILED(dev_->CreateUnorderedAccessView(stat_buf_, &uavd, &stat_uav_))) {
      shutdown();
      return false;
    }
    D3D11_BUFFER_DESC stb {};
    stb.ByteWidth = 4u * sizeof(uint32_t);
    stb.Usage = D3D11_USAGE_STAGING;
    stb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev_->CreateBuffer(&stb, nullptr, &stat_staging_))) {
      shutdown();
      return false;
    }

    for (int i = 0; i < 3; ++i) {
      D3D11_QUERY_DESC qd {};
      qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
      (void) dev_->CreateQuery(&qd, &ts_disjoint_[i]);
      qd.Query = D3D11_QUERY_TIMESTAMP;
      (void) dev_->CreateQuery(&qd, &ts_begin_[i]);
      (void) dev_->CreateQuery(&qd, &ts_end_[i]);
      ts_pending_[i] = 0;
    }
    ts_slot_ = 0;

    first_run_tp_ = {};
    last_log_tp_ = {};
    ready_ = true;
    BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] initialized (mode=" << cfg_.mode
                    << " fps=" << cfg_.fps
                    << " tiles=" << cfg_.tile_w << "x" << cfg_.tile_h
                    << " fovea=" << cfg_.fovea_pct << "%)";
    return true;
  }

  void vr_mv_estimator_t::shutdown() {
    ready_ = false;
    have_prev_ = false;
    staged_ = false;
    dispatched_ = false;
    host_off_notice_pending_ = false;
    late_win_.reset();
    {
      std::lock_guard lk {out_mtx_};
      has_pending_ = false;
      pending_compressed_.clear();
      pending_grid_w_ = pending_grid_h_ = 0;
    }
    safe_release(staged_srv_);
    cur_src_w_ = cur_src_h_ = cur_roi_h_ = 0;
    out_w_ = out_h_ = 0;
    use_l3_ = false;
    safe_release(cs_luma_down4_);
    safe_release(cs_down2_);
    safe_release(cs_search_l4_);
    safe_release(cs_refine_l3_);
    safe_release(cs_filter_pack_);
    safe_release(cs_filter_pack_l3_);
    safe_release(samp_linear_);
    safe_release(cb_);
    safe_release(down2_cb_);
    for (int i = 0; i < 3; ++i) {
      safe_release(ts_disjoint_[i]);
      safe_release(ts_begin_[i]);
      safe_release(ts_end_[i]);
      ts_pending_[i] = 0;
    }
    safe_release(l2_tex_); safe_release(l2_srv_); safe_release(l2_uav_);
    for (int i = 0; i < 2; ++i) {
      safe_release(l3_tex_[i]); safe_release(l3_srv_[i]); safe_release(l3_uav_[i]);
      safe_release(l4_tex_[i]); safe_release(l4_srv_[i]); safe_release(l4_uav_[i]);
    }
    safe_release(flow_l4_tex_); safe_release(flow_l4_srv_); safe_release(flow_l4_uav_);
    safe_release(flow_l3_tex_); safe_release(flow_l3_srv_); safe_release(flow_l3_uav_);
    safe_release(out_mv_buf_); safe_release(out_mv_uav_); safe_release(out_mv_staging_);
    safe_release(stat_buf_); safe_release(stat_uav_); safe_release(stat_staging_);
    dev_ = nullptr;
    ctx_ = nullptr;
  }

  bool vr_mv_estimator_t::ensure_targets(int src_w, int src_h, int roi_h) {
    if (cur_src_w_ == src_w && cur_src_h_ == src_h && cur_roi_h_ == roi_h && out_mv_buf_) {
      return true;
    }
    if (src_w < 64 || src_h < 32 || roi_h < 32) {
      return false;
    }
    const uint32_t l4_w = std::max<uint32_t>(8u, (static_cast<uint32_t>(src_w) / 16u) & ~1u);
    const uint32_t l4_h = std::max<uint32_t>(4u, static_cast<uint32_t>(roi_h) / 16u);
    const uint32_t l3_w = l4_w * 2u;
    const uint32_t l3_h = l4_h * 2u;
    const uint32_t l2_w = l3_w * 2u;
    const uint32_t l2_h = l3_h * 2u;
    // 優先使用 1/8 細網格 (l3)；若來源過大超過 vr_mv_codec 上限才自動回退 1/16 (l4)
    bool use_l3 = false;
    uint32_t out_w = 0, out_h = 0;
    if (l3_w <= VRMV_MAX_GRID_W && l3_h <= VRMV_MAX_GRID_H) {
      use_l3 = true;
      out_w = l3_w;
      out_h = l3_h;
    } else if (l4_w <= VRMV_MAX_GRID_W && l4_h <= VRMV_MAX_GRID_H) {
      use_l3 = false;
      out_w = l4_w;
      out_h = l4_h;
    } else {
      BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] grid " << l4_w << "x" << l4_h << " exceeds codec limit";
      return false;
    }

    // §REVIEW-1215 R017：任何一步失敗都不可讓舊的 cur_src_* 欄位搭配新尺寸／不完整的資源；
    // 一律釋放本次可能已建立的資源並清掉快取欄位（以及參考幀），讓下一次呼叫老實重建。
    auto cleanup_partial = [this]() {
      safe_release(l2_tex_); safe_release(l2_srv_); safe_release(l2_uav_);
      for (int i = 0; i < 2; ++i) {
        safe_release(l3_tex_[i]); safe_release(l3_srv_[i]); safe_release(l3_uav_[i]);
        safe_release(l4_tex_[i]); safe_release(l4_srv_[i]); safe_release(l4_uav_[i]);
      }
      safe_release(flow_l4_tex_); safe_release(flow_l4_srv_); safe_release(flow_l4_uav_);
      safe_release(flow_l3_tex_); safe_release(flow_l3_srv_); safe_release(flow_l3_uav_);
      safe_release(out_mv_buf_); safe_release(out_mv_uav_); safe_release(out_mv_staging_);
      cur_src_w_ = cur_src_h_ = cur_roi_h_ = 0;
      out_w_ = out_h_ = 0;
      have_prev_ = false;
    };

    if (!make_r_tex(dev_, l2_w, l2_h, DXGI_FORMAT_R16_FLOAT, l2_tex_, l2_srv_, l2_uav_) ||
        !make_r_tex(dev_, l3_w, l3_h, DXGI_FORMAT_R16_FLOAT, l3_tex_[0], l3_srv_[0], l3_uav_[0]) ||
        !make_r_tex(dev_, l3_w, l3_h, DXGI_FORMAT_R16_FLOAT, l3_tex_[1], l3_srv_[1], l3_uav_[1]) ||
        !make_r_tex(dev_, l4_w, l4_h, DXGI_FORMAT_R16_FLOAT, l4_tex_[0], l4_srv_[0], l4_uav_[0]) ||
        !make_r_tex(dev_, l4_w, l4_h, DXGI_FORMAT_R16_FLOAT, l4_tex_[1], l4_srv_[1], l4_uav_[1]) ||
        !make_r_tex(dev_, l4_w, l4_h, DXGI_FORMAT_R16G16B16A16_FLOAT, flow_l4_tex_, flow_l4_srv_, flow_l4_uav_) ||
        !make_r_tex(dev_, l3_w, l3_h, DXGI_FORMAT_R16G16B16A16_FLOAT, flow_l3_tex_, flow_l3_srv_, flow_l3_uav_)) {
      cleanup_partial();
      return false;
    }

    safe_release(out_mv_buf_);
    safe_release(out_mv_uav_);
    safe_release(out_mv_staging_);

    const uint32_t n_cells = out_w * out_h;
    D3D11_BUFFER_DESC mb {};
    mb.ByteWidth = n_cells * sizeof(uint32_t);
    mb.Usage = D3D11_USAGE_DEFAULT;
    mb.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    mb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    mb.StructureByteStride = sizeof(uint32_t);
    if (FAILED(dev_->CreateBuffer(&mb, nullptr, &out_mv_buf_))) {
      cleanup_partial();
      return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd {};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.NumElements = n_cells;
    if (FAILED(dev_->CreateUnorderedAccessView(out_mv_buf_, &uavd, &out_mv_uav_))) {
      cleanup_partial();
      return false;
    }
    D3D11_BUFFER_DESC msb {};
    msb.ByteWidth = n_cells * sizeof(uint32_t);
    msb.Usage = D3D11_USAGE_STAGING;
    msb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev_->CreateBuffer(&msb, nullptr, &out_mv_staging_))) {
      cleanup_partial();
      return false;
    }

    cur_src_w_ = src_w;
    cur_src_h_ = src_h;
    cur_roi_h_ = roi_h;
    l2_w_ = l2_w; l2_h_ = l2_h;
    l3_w_ = l3_w; l3_h_ = l3_h;
    l4_w_ = l4_w; l4_h_ = l4_h;
    out_w_ = out_w;
    out_h_ = out_h;
    use_l3_ = use_l3;
    have_prev_ = false;
    BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] grid configured: " << out_w_ << "x" << out_h_
                    << (use_l3_ ? " (1/8)" : " (1/16 fallback)");
    return true;
  }

  void vr_mv_estimator_t::stage(
    ID3D11ShaderResourceView *src_srv,
    int width,
    int height,
    bool is_fp16,
    const ::video::vr_frame_meta_t &meta,
    int enc_div,
    bool has_game_mv
  ) {
    safe_release(staged_srv_);
    staged_ = false;
    if (dispatched_) {
      // 上一輪已 dispatch 的 GPU 工作不可直接蓋掉，先收尾以維持統計與參考狀態一致
      finish_staged();
      std::lock_guard lk {out_mtx_};
      has_pending_ = false;
      pending_compressed_.clear();
    }

    if (enc_div <= 0) {
      idle();  // §VR-MV-HALF：呼叫端沒有另外分流時（run()）也一樣不估
      return;
    }
    if (!ready_ || !src_srv || cfg_.mode <= 0) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (first_run_tp_ == std::chrono::steady_clock::time_point {}) {
      first_run_tp_ = now;
      last_log_tp_ = now;
    }

    if (has_game_mv && cfg_.mode != 2) {
      ++stat_gamemv_skip_;
      have_prev_ = false;
      // §REVIEW-1215 R017：略過的幀不能被當成「上一張到這一張的間隔」，否則下一張正常幀的 dt 會超過門檻而被誤判過慢
      prev_tp_ = {};
      log_stats_if_due(now);
      return;
    }

    if (auto_off_) {
      if (now < auto_off_until_) {
        log_stats_if_due(now);
        return;
      }
      auto_off_ = false;
      host_off_notice_pending_ = false;  // 又開始算向量了，還沒送出的停用通知作廢
      slow_since_ = {};
      late_win_.reset();
      have_prev_ = false;
      // §REVIEW-1203 #44：冷卻期間 prev_tp_ 沒更新，重試後第一張的 dt 會等於整段冷卻時間，不能算進去；
      // 連續 15 秒沒有變慢才把 fail_streak_ 歸零，從這次重試起算（不是從第一次執行起算）。
      retry_tp_ = now;
      prev_tp_ = {};
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] retrying after cooldown (streak=" << fail_streak_ << ")";
    }

    src_srv->AddRef();
    staged_srv_ = src_srv;
    staged_w_ = width;
    staged_h_ = height;
    staged_is_fp16_ = is_fp16;
    staged_meta_ = meta;
    staged_enc_div_ = enc_div;
    staged_has_game_mv_ = has_game_mv;
    staged_now_ = now;
    staged_ = true;
  }

  void vr_mv_estimator_t::idle() {
    safe_release(staged_srv_);
    staged_ = false;
    if (dispatched_) {
      finish_staged();
    }
    if (!ready_ || cfg_.mode <= 0) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    // 上一張參考作廢：下一次 stage() 的第一張 pair_ok＝false（歸零標記），不會拿全速時期的影像去比。
    // 計時基準也清掉：閒置的時間不可以算成「兩張之間隔太久」（自動停用的判斷）
    have_prev_ = false;
    prev_tp_ = {};
    slow_since_ = {};
    late_win_.reset();
    {
      std::lock_guard lk {out_mtx_};
      has_pending_ = false;  // 切回全速的那一刻立刻停：還沒取走的那一筆不送
    }
    ++stat_half_idle_;
    log_stats_if_due(now);
  }

  void vr_mv_estimator_t::dispatch_staged() {
    if (!staged_ || !ready_ || !staged_srv_) {
      safe_release(staged_srv_);
      staged_ = false;
      return;
    }
    ID3D11ShaderResourceView *src_srv = staged_srv_;
    staged_srv_ = nullptr;
    staged_ = false;

    const int width = staged_w_;
    const int height = staged_h_;
    const bool is_fp16 = staged_is_fp16_;
    const ::video::vr_frame_meta_t meta = staged_meta_;
    const int enc_div = staged_enc_div_;
    const auto now = staged_now_;

    const auto srv_guard = std::unique_ptr<ID3D11ShaderResourceView, void (*)(ID3D11ShaderResourceView *)>(
      src_srv, [](ID3D11ShaderResourceView *p) { if (p) p->Release(); }
    );

    const bool is_tiles = (cfg_.tile_w > 0 && cfg_.tile_h > 0 && height >= cfg_.tile_h * 2);
    const int roi_h = is_tiles ? cfg_.tile_h : height;
    if (!ensure_targets(width, height, roi_h)) {
      return;
    }

    bool pair_ok = false;
    float wvec[4] {0.0f, 0.0f, 0.0f, 0.0f};
    if (have_prev_ && meta.valid) {
      const bool frame_contiguous = (meta.frame_id == 0 || prev_frame_id_ == 0 || (meta.frame_id >= prev_frame_id_ && meta.frame_id - prev_frame_id_ <= 3));
      if (frame_contiguous) {
        const float *a = prev_rot_;
        const float *b = meta.rot;
        const float ax = -a[0], ay = -a[1], az = -a[2], aw = a[3];
        float d0 = aw * b[0] + ax * b[3] + ay * b[2] - az * b[1];
        float d1 = aw * b[1] - ax * b[2] + ay * b[3] + az * b[0];
        float d2 = aw * b[2] + ax * b[1] - ay * b[0] + az * b[3];
        float d3 = aw * b[3] - ax * b[0] - ay * b[1] - az * b[2];
        if (d3 < 0.0f) {
          d0 = -d0; d1 = -d1; d2 = -d2; d3 = -d3;
        }
        if (d3 > 0.9962f) {
          wvec[0] = 2.0f * d0;
          wvec[1] = 2.0f * d1;
          wvec[2] = 2.0f * d2;
          pair_ok = true;
        } else {
          ++stat_rot_skip_;
        }
      }
    }

    const int cur = cur_pair_;
    const int prev = cur ^ 1;
    const bool foveated = !is_tiles && meta.foveated && cfg_.fovea_pct > 100 && cfg_.fovea_pct <= 250;
    const float fov_a = foveated ? (100.0f / static_cast<float>(cfg_.fovea_pct)) : 1.0f;
    const float fov_u0 = (foveated && cfg_.fovea_inset_u0 >= 1000 && cfg_.fovea_inset_u0 <= 9000) ? (static_cast<float>(cfg_.fovea_inset_u0) / 10000.0f) : 0.0f;
    const float cx_l = (meta.fovea_centre[0][0] > 0.05f && meta.fovea_centre[0][0] < 0.95f) ? meta.fovea_centre[0][0] : cfg_.cx_l;
    const float cx_r = (meta.fovea_centre[1][0] > 0.05f && meta.fovea_centre[1][0] < 0.95f) ? meta.fovea_centre[1][0] : cfg_.cx_r;
    const float cy_l = (meta.fovea_centre[0][1] > 0.05f && meta.fovea_centre[0][1] < 0.95f) ? meta.fovea_centre[0][1] : cfg_.cy_l;
    const float cy_r = (meta.fovea_centre[1][1] > 0.05f && meta.fovea_centre[1][1] < 0.95f) ? meta.fovea_centre[1][1] : cfg_.cy_r;

    D3D11_MAPPED_SUBRESOURCE mapped {};
    // §REVIEW-1215 R017：Map 失敗不能沿用上一幀的常數緩衝硬算，放棄本次 dispatch（不設 dispatched_）
    if (FAILED(ctx_->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      prev_tp_ = {};
      have_prev_ = false;
      return;
    }
    {
      cb_t cb {};
      cb.src_w = static_cast<uint32_t>(width);
      cb.src_h = static_cast<uint32_t>(height);
      cb.roi_h = static_cast<uint32_t>(roi_h);
      cb.l2_w = l2_w_; cb.l2_h = l2_h_;
      cb.l3_w = l3_w_; cb.l3_h = l3_h_;
      cb.l4_w = l4_w_; cb.l4_h = l4_h_;
      cb.flags = (is_fp16 ? 1u : 0u) | (pair_ok ? 2u : 0u) | (foveated ? 4u : 0u);
      cb.fv[0] = fov_a; cb.fv[1] = cx_l; cb.fv[2] = cx_r; cb.fv[3] = cy_l;
      cb.cyR = cy_r; cb.fu = fov_u0;
      cb.tan_w = std::max(0.5f, cfg_.tan_w);
      cb.tan_h = std::max(0.5f, cfg_.tan_h);
      std::memcpy(cb.wvec, wvec, sizeof(wvec));
      std::memcpy(mapped.pData, &cb, sizeof(cb));
      ctx_->Unmap(cb_, 0);
    }

    const int qslot = ts_slot_;
    const bool timed = ts_disjoint_[qslot] && ts_begin_[qslot] && ts_end_[qslot] && ts_pending_[qslot] == 0;
    if (timed) {
      ctx_->Begin(ts_disjoint_[qslot]);
      ctx_->End(ts_begin_[qslot]);
    }

    ID3D11Buffer *cbs[2] = {cb_, down2_cb_};
    ID3D11SamplerState *samps[1] = {samp_linear_};
    ctx_->CSSetConstantBuffers(0, 2, cbs);
    ctx_->CSSetSamplers(0, 1, samps);

    ID3D11ShaderResourceView *null_srvs[3] = {nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView *null_uavs[2] = {nullptr, nullptr};

    // Pass 1: src_tex -> L2
    {
      ID3D11ShaderResourceView *srvs[1] = {src_srv};
      ID3D11UnorderedAccessView *uavs[1] = {l2_uav_};
      ctx_->CSSetShader(cs_luma_down4_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 1, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(l2_w_), div_ceil_16(l2_h_), 1);
      ctx_->CSSetShaderResources(0, 1, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    }

    // §REVIEW-1215 R017：Pass 2 的 down2 常數緩衝 Map 失敗時同樣放棄本次 dispatch，並收尾 timestamp query
    auto abort_dispatch = [&]() {
      if (timed) {
        ctx_->End(ts_end_[qslot]);
        ctx_->End(ts_disjoint_[qslot]);
        ts_pending_[qslot] = 1;
        ts_slot_ = (qslot + 1) % 3;
      }
      ctx_->CSSetShader(nullptr, nullptr, 0);
      prev_tp_ = {};
      have_prev_ = false;
    };

    // Pass 2a: L2 -> L3
    {
      if (FAILED(ctx_->Map(down2_cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        abort_dispatch();
        return;
      }
      down2_cb_t dcb {l2_w_, l2_h_, l3_w_, l3_h_};
      std::memcpy(mapped.pData, &dcb, sizeof(dcb));
      ctx_->Unmap(down2_cb_, 0);
      ID3D11ShaderResourceView *srvs[1] = {l2_srv_};
      ID3D11UnorderedAccessView *uavs[1] = {l3_uav_[cur]};
      ctx_->CSSetShader(cs_down2_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 1, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(l3_w_), div_ceil_16(l3_h_), 1);
      ctx_->CSSetShaderResources(0, 1, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    }

    // Pass 2b: L3 -> L4
    {
      if (FAILED(ctx_->Map(down2_cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        abort_dispatch();
        return;
      }
      down2_cb_t dcb {l3_w_, l3_h_, l4_w_, l4_h_};
      std::memcpy(mapped.pData, &dcb, sizeof(dcb));
      ctx_->Unmap(down2_cb_, 0);
      ID3D11ShaderResourceView *srvs[1] = {l3_srv_[cur]};
      ID3D11UnorderedAccessView *uavs[1] = {l4_uav_[cur]};
      ctx_->CSSetShader(cs_down2_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 1, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(l4_w_), div_ceil_16(l4_h_), 1);
      ctx_->CSSetShaderResources(0, 1, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    }

    // Pass 3: search L4
    {
      ID3D11ShaderResourceView *srvs[2] = {l4_srv_[cur], l4_srv_[pair_ok ? prev : cur]};
      ID3D11UnorderedAccessView *uavs[1] = {flow_l4_uav_};
      ctx_->CSSetShader(cs_search_l4_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 2, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(l4_w_), div_ceil_16(l4_h_), 1);
      ctx_->CSSetShaderResources(0, 2, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    }

    // Pass 4: refine L3
    {
      ID3D11ShaderResourceView *srvs[3] = {l3_srv_[cur], l3_srv_[pair_ok ? prev : cur], flow_l4_srv_};
      ID3D11UnorderedAccessView *uavs[1] = {flow_l3_uav_};
      ctx_->CSSetShader(cs_refine_l3_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 3, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(l3_w_), div_ceil_16(l3_h_), 1);
      ctx_->CSSetShaderResources(0, 3, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    }

    // Clear stat buffer & Pass 5: filter & pack (1/8 or 1/16 fallback)
    const UINT zeros[4] = {0, 0, 0, 0};
    ctx_->ClearUnorderedAccessViewUint(stat_uav_, zeros);
    {
      ID3D11ShaderResourceView *srvs[3] = {flow_l3_srv_, nullptr, use_l3_ ? nullptr : flow_l4_srv_};
      ID3D11UnorderedAccessView *uavs[2] = {out_mv_uav_, stat_uav_};
      ctx_->CSSetShader(use_l3_ ? cs_filter_pack_l3_ : cs_filter_pack_, nullptr, 0);
      ctx_->CSSetShaderResources(0, 3, srvs);
      ctx_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
      ctx_->Dispatch(div_ceil_16(out_w_), div_ceil_16(out_h_), 1);
      ctx_->CSSetShaderResources(0, 3, null_srvs);
      ctx_->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    }

    ctx_->CSSetShader(nullptr, nullptr, 0);
    if (timed) {
      ctx_->End(ts_end_[qslot]);
      ctx_->End(ts_disjoint_[qslot]);
      ts_pending_[qslot] = 1;
      ts_slot_ = (qslot + 1) % 3;
    }

    ctx_->CopyResource(out_mv_staging_, out_mv_buf_);
    ctx_->CopyResource(stat_staging_, stat_buf_);
    // 立即推給 GPU 排程，讓 D3D11 compute 與硬體 NVENC 同步並行
    ctx_->Flush();

    dispatched_pair_ok_ = pair_ok;
    dispatched_meta_ = meta;
    dispatched_enc_div_ = enc_div;
    dispatched_now_ = now;
    dispatched_ = true;
  }

  void vr_mv_estimator_t::finish_staged() {
    if (!dispatched_ || !ready_) {
      dispatched_ = false;
      return;
    }
    dispatched_ = false;

    const bool pair_ok = dispatched_pair_ok_;
    const ::video::vr_frame_meta_t meta = dispatched_meta_;
    const int enc_div = dispatched_enc_div_;
    const auto now = dispatched_now_;

    const auto t_cpu0 = std::chrono::steady_clock::now();
    const uint32_t n_cells = out_w_ * out_h_;
    vx_scratch_.resize(n_cells);
    vy_scratch_.resize(n_cells);

    D3D11_MAPPED_SUBRESOURCE mapped {};
    uint32_t stats[4] {0, 0, 0, 0};
    const auto t_map0 = std::chrono::steady_clock::now();
    const HRESULT map_stat_hr = ctx_->Map(stat_staging_, 0, D3D11_MAP_READ, 0, &mapped);
    const auto t_map1 = std::chrono::steady_clock::now();
    const double wait_ms = std::chrono::duration<double, std::milli>(t_map1 - t_map0).count();
    if (SUCCEEDED(map_stat_hr)) {
      std::memcpy(stats, mapped.pData, sizeof(stats));
      ctx_->Unmap(stat_staging_, 0);
    }

    bool mapped_mv = false;
    if (SUCCEEDED(ctx_->Map(out_mv_staging_, 0, D3D11_MAP_READ, 0, &mapped))) {
      const auto *src_u32 = static_cast<const uint32_t *>(mapped.pData);
      for (uint32_t i = 0; i < n_cells; ++i) {
        const uint32_t p = src_u32[i];
        vx_scratch_[i] = static_cast<int16_t>(static_cast<uint16_t>(p & 0xFFFFu));
        vy_scratch_[i] = static_cast<int16_t>(static_cast<uint16_t>((p >> 16) & 0xFFFFu));
      }
      ctx_->Unmap(out_mv_staging_, 0);
      mapped_mv = true;
    }

    if (cfg_.test_delay_ms > 0) {
      const double elapsed_s = std::chrono::duration<double>(now - first_run_tp_).count();
      if (cfg_.test_delay_secs <= 0 || elapsed_s < static_cast<double>(cfg_.test_delay_secs)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.test_delay_ms));
      }
    }

    const bool low_conf = pair_ok && is_low_confidence_frame(n_cells, stats[0], stats[1], stats[2], stats[3]);
    if (low_conf || !pair_ok) {
      std::fill(vx_scratch_.begin(), vx_scratch_.end(), static_cast<int16_t>(0));
      std::fill(vy_scratch_.begin(), vy_scratch_.end(), static_cast<int16_t>(0));
      if (low_conf) {
        ++stat_low_conf_;
      }
    }

    uint8_t codec_flags = ::vr::mv_codec::k_flag_server_assist | ::vr::mv_codec::k_flag_head_rot_subtracted;
    if (!pair_ok || low_conf) {
      codec_flags |= ::vr::mv_codec::k_flag_reset;
    }

    double reduce_ms = 0.0;  // §VR-MV-BUDGET：省流量多花的 CPU，不算進下面的自動停用（那是在看 GPU 跟不跟得上）
    if (mapped_mv) {
      std::vector<uint8_t> comp;
      uint16_t gw = 0, gh = 0;
      const auto t_enc0 = std::chrono::steady_clock::now();
      const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
      budget_.set_rate(video_kbps_, (live_fps_ > 0 ? live_fps_ : cfg_.fps) / std::max(1, enc_div), now_us);
      const bool encoded = ::vr::mv_codec::encode_budgeted(
        budget_,
        now_us,
        static_cast<uint16_t>(out_w_),
        static_cast<uint16_t>(out_h_),
        codec_flags,
        vx_scratch_.data(),
        vy_scratch_.data(),
        comp,
        gw,
        gh,
        &lz4_scratch_
      );
      if (budget_.level() > 0) {
        reduce_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_enc0).count();
      }
      if (encoded) {
        std::lock_guard lk {out_mtx_};
        pending_compressed_ = std::move(comp);
        pending_grid_w_ = gw;
        pending_grid_h_ = gh;
        has_pending_ = true;
        stat_bytes_ += pending_compressed_.size();
      }
    }

    // 非阻塞收割已完成的 GPU timestamp 查詢，純觀測 GPU 計算本身耗時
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
          ctx_->GetData(ts_end_[i], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
          !dj.Disjoint && dj.Frequency > 0 && e >= b) {
        const double q_ms = static_cast<double>(e - b) * 1000.0 / static_cast<double>(dj.Frequency);
        stat_gpu_q_ms_sum_ += q_ms;
        stat_gpu_q_ms_max_ = std::max(stat_gpu_q_ms_max_, q_ms);
        ++stat_gpu_q_n_;
      }
      ts_pending_[i] = 0;
    }

    const double cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cpu0).count();
    const double pack_ms = std::max(0.0, cpu_ms - wait_ms);
    const double dt_ms = (prev_tp_ != std::chrono::steady_clock::time_point {})
                         ? std::chrono::duration<double, std::milli>(now - prev_tp_).count()
                         : 0.0;

    ++stat_frames_;
    stat_wait_ms_sum_ += wait_ms;
    stat_pack_ms_sum_ += pack_ms;
    stat_cpu_ms_sum_ += cpu_ms;
    stat_cpu_ms_max_ = std::max(stat_cpu_ms_max_, cpu_ms);

    const int eff_fps = std::max(15, (live_fps_ > 0 ? live_fps_ : cfg_.fps) / std::max(1, enc_div));
    const double interval_ms = 1000.0 / static_cast<double>(eff_fps);
    // §VR-MV-AFTER-SEND：這段收尾現在排在影像送出之後，cpu_ms 就是「影像送出到向量好」。送出端最多等 2 ms
    // （stream.cpp 的 wait_ready），比 k_late_ms 晚的向量算完也沒人送；門檻（一張間隔的四成）比這個寬，
    // 中間那一段每張都白算、頭盔卻一直等不到。一秒內超過四分之一來不及就算超標，照下面 15 秒的規則停用，讓頭盔自己估
    const bool too_late = late_win_.on_picture(std::chrono::duration<double>(now.time_since_epoch()).count(), cpu_ms);
    if (late_win_.restarted) {
      slow_since_ = {};  // 中斷過（遊戲自己的向量接手了一段、換擷取環）：中斷前累積的「已經慢了幾秒」不算連續
    }
    const bool over_budget = too_late || (cpu_ms - reduce_ms > 0.40 * interval_ms) || (dt_ms > 1.25 * interval_ms && dt_ms < 250.0);
    if (over_budget) {
      last_slow_tp_ = now;
      if (slow_since_ == std::chrono::steady_clock::time_point {}) {
        slow_since_ = now;
      } else if (std::chrono::duration<double>(now - slow_since_).count() >= 15.0) {
        auto_off_ = true;
        ++fail_streak_;
        const double cool = retry_cooldown_secs(fail_streak_);
        auto_off_until_ = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(cool));
        host_off_notice_pending_ = true;
        BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] auto_off triggered (cpu=" << cpu_ms
                           << "ms, dt=" << dt_ms << "ms, budget=" << (0.40 * interval_ms)
                           << "ms, late=" << (too_late ? 1 : 0)
                           << ", streak=" << fail_streak_ << ", cooldown=" << cool << "s)";
      }
    } else {
      slow_since_ = {};
      if (fail_streak_ > 0 && std::chrono::duration<double>(now - std::max(retry_tp_, last_slow_tp_)).count() > 15.0) {
        fail_streak_ = 0;
      }
    }

    cur_pair_ ^= 1;
    have_prev_ = meta.valid;
    prev_frame_id_ = meta.frame_id;
    std::memcpy(prev_rot_, meta.rot, sizeof(prev_rot_));
    prev_tp_ = now;
    log_stats_if_due(now);
  }

  void vr_mv_estimator_t::run(
    ID3D11ShaderResourceView *src_srv,
    int width,
    int height,
    bool is_fp16,
    const ::video::vr_frame_meta_t &meta,
    int enc_div,
    bool has_game_mv
  ) {
    stage(src_srv, width, height, is_fp16, meta, enc_div, has_game_mv);
    dispatch_staged();
    finish_staged();
  }

  void vr_mv_estimator_t::log_stats_if_due(std::chrono::steady_clock::time_point now) {
    if (last_log_tp_ == std::chrono::steady_clock::time_point {}) {
      last_log_tp_ = now;
      return;
    }
    const double secs = std::chrono::duration<double>(now - last_log_tp_).count();
    if (secs < 10.0) {
      return;
    }
    const double avg_wait = stat_frames_ > 0 ? (stat_wait_ms_sum_ / static_cast<double>(stat_frames_)) : 0.0;
    const double avg_pack = stat_frames_ > 0 ? (stat_pack_ms_sum_ / static_cast<double>(stat_frames_)) : 0.0;
    const double avg_cpu = stat_frames_ > 0 ? (stat_cpu_ms_sum_ / static_cast<double>(stat_frames_)) : 0.0;
    const double avg_gpu_q = stat_gpu_q_n_ > 0 ? (stat_gpu_q_ms_sum_ / static_cast<double>(stat_gpu_q_n_)) : 0.0;
    const double avg_kbps = secs > 0.0 ? (static_cast<double>(stat_bytes_) * 8.0 / 1000.0 / secs) : 0.0;
    BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] server 10s: frames=" << stat_frames_
                    << " grid=" << out_w_ << "x" << out_h_
                    << " auto_off=" << (auto_off_ ? 1 : 0)
                    << " low_conf=" << stat_low_conf_
                    << " rot_skip=" << stat_rot_skip_
                    << " gamemv_skip=" << stat_gamemv_skip_
                    << " gpu_q_avg=" << avg_gpu_q << "ms gpu_q_max=" << stat_gpu_q_ms_max_ << "ms"
                    << " wait_avg=" << avg_wait << "ms pack_avg=" << avg_pack << "ms"
                    << " cpu_avg=" << avg_cpu << "ms cpu_max=" << stat_cpu_ms_max_ << "ms"
                    << " mv_kbps=" << avg_kbps
                    << " level=" << budget_.level()
                    << " budget_kbps=" << budget_.budget()
                    << " video_kbps=" << budget_.video_kbps()
                    << " level_switches=" << (budget_.switches() - stat_level_switches_)
                    // §VR-MV-HALF：只在半速時才算的場次，這 10 秒有幾張是全速（沒估、沒送）；沒有就不印，其他場次這一行不變
                    << (stat_half_idle_ > 0 ? " half_idle=" + std::to_string(stat_half_idle_) : std::string());
    stat_half_idle_ = 0;
    stat_level_switches_ = budget_.switches();
    last_log_tp_ = now;
    stat_frames_ = 0;
    stat_low_conf_ = 0;
    stat_bytes_ = 0;
    stat_rot_skip_ = 0;
    stat_gamemv_skip_ = 0;
    stat_wait_ms_sum_ = 0.0;
    stat_pack_ms_sum_ = 0.0;
    stat_cpu_ms_sum_ = 0.0;
    stat_cpu_ms_max_ = 0.0;
    stat_gpu_q_ms_sum_ = 0.0;
    stat_gpu_q_ms_max_ = 0.0;
    stat_gpu_q_n_ = 0;
  }

  std::shared_ptr<::video::vr_game_mv_job_t> vr_mv_estimator_t::begin_job() {
    if (!ready_) {
      return nullptr;
    }
    if (staged_ || dispatched_) {
      return std::make_shared<::video::vr_game_mv_job_t>();
    }
    std::lock_guard lk {out_mtx_};
    if (host_off_notice_pending_) {
      host_off_notice_pending_ = false;
      has_pending_ = false;  // 停用前算好的最後一筆不要再送：client 看到向量會以為又恢復了
      pending_compressed_.clear();
      auto job = std::make_shared<::video::vr_game_mv_job_t>();
      const auto m = ::vr::mv_codec::make_host_off_marker();
      job->compressed.assign(m.begin(), m.end());
      job->state.store(::video::vr_game_mv_job_t::ready, std::memory_order_release);
      return job;
    }
    if (has_pending_) {
      return std::make_shared<::video::vr_game_mv_job_t>();
    }
    return nullptr;
  }

  void vr_mv_estimator_t::finish_job(const std::shared_ptr<::video::vr_game_mv_job_t> &job) {
    // 若 begin_job() 已標成 ready（停用通知），不可再寫入 job->compressed 或 state（廣播執行緒可能正在讀）
    const bool need_complete = job && job->state.load(std::memory_order_acquire) == ::video::vr_game_mv_job_t::pending;
    if (!ready_) {
      safe_release(staged_srv_);
      staged_ = false;
      dispatched_ = false;
      if (need_complete) {
        job->state.store(::video::vr_game_mv_job_t::failed, std::memory_order_release);
      }
      return;
    }
    if (staged_) {
      if (need_complete) {
        dispatch_staged();
      } else {
        // 編碼失敗或條件不符（on_submitted 沒跑到）：不白做 GPU compute，清掉參考避免下一張誤比
        safe_release(staged_srv_);
        staged_ = false;
        have_prev_ = false;
        prev_tp_ = {};
      }
    }
    if (dispatched_) {
      // 即使 job 為 nullptr 也要收尾：統計、參考影像更新與自動停用判斷都在 finish_staged() 裡
      finish_staged();
    }
    if (!need_complete) {
      std::lock_guard lk {out_mtx_};
      has_pending_ = false;
      pending_compressed_.clear();
      return;
    }

    // 剛才的收尾如果觸發了停用，通知不在這裡送：這一張多半已經超過送出端等待的 2 ms，塞進來幾乎一定沒人讀，
    // 之後又不再估、也就不會再有機會送。留給下一張的 begin_job()，它在影像送出前就是 ready，一定送得到。
    // 這一張照送剛算好的向量
    std::vector<uint8_t> comp;
    {
      std::lock_guard lk {out_mtx_};
      if (has_pending_) {
        comp = std::move(pending_compressed_);
        has_pending_ = false;
      }
    }

    if (!comp.empty()) {
      job->compressed = std::move(comp);
      job->state.store(::video::vr_game_mv_job_t::ready, std::memory_order_release);
    } else {
      job->state.store(::video::vr_game_mv_job_t::failed, std::memory_order_release);
    }
  }

}  // namespace platf::dxgi
