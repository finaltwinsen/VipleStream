/**
 * @file src/platform/windows/vr_fruc_mv.h
 * @brief §VR-FRUC-SRV：VR 串流的 server 協力向量計算（Windows D3D11 compute + vr_mv_codec 壓縮）。
 *
 * 對照平面 §FLAT-FRUC-SRV，並在多頭盔架構下保留每眼隔離、扣已知頭部旋轉角速度（算出純殘差 MV）、
 * 注視點（tiles 與 curve/inset）均勻對齊、單幀信心門檻與慢主機 15 秒自動停用／冷卻重試。
 */
#pragma once

#include <d3d11.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "src/video.h"

namespace platf::dxgi {

  /// 來自 /launch 與編碼設定的 VR server 協力向量幾何參數
  struct vr_mv_session_cfg_t {
    int mode = 1;            ///< 0=disabled, 1=enabled, 2=force_image
    int fps = 90;            ///< 主機串流更新率（含 half-rate 等實際節拍）
    int tile_w = 0;          ///< tiles 模式下單塊寬；0 = 非 tiles
    int tile_h = 0;          ///< tiles 模式下單塊高；0 = 非 tiles
    int fovea_pct = 100;     ///< 非 tiles 時注視點密度（100=無壓縮, >100=壓縮）
    int fovea_inset_u0 = 0;  ///< 分段曲線 u0 * 10000（0=三次曲線）
    float tan_w = 3.2f;      ///< 一眼水平 FOV tan(|L|) + tan(|R|)
    float tan_h = 3.2f;      ///< 一眼垂直 FOV tan(|D|) + tan(|U|)
    float cx_l = 0.5f;       ///< 左眼正前方水平 UV (0..1)
    float cx_r = 0.5f;       ///< 右眼正前方水平 UV (0..1)
    float cy_l = 0.5f;       ///< 左眼正前方垂直 UV (0..1)
    float cy_r = 0.5f;       ///< 右眼正前方垂直 UV (0..1)
    int test_delay_ms = 0;   ///< 診斷用（人工加入 GPU/CPU 延遲觸發 auto_off）
    int test_delay_secs = 0; ///< 診斷用（持續幾秒後停止注入延遲以便測試冷卻回復）
  };

  class vr_mv_estimator_t {
  public:
    ~vr_mv_estimator_t() {
      shutdown();
    }

    void configure(const vr_mv_session_cfg_t &cfg);
    bool init(ID3D11Device *dev, ID3D11DeviceContext *ctx);
    void shutdown();

    bool ok() const noexcept {
      return ready_;
    }

    bool auto_off() const noexcept {
      return auto_off_;
    }

    /**
     * @brief 在 convert() 上計算這一幀的 server 協力殘差 MV，並編碼成 vr::mv_codec 格式暫存待 take()。
     */
    void run(
      ID3D11ShaderResourceView *src_srv,
      int width,
      int height,
      bool is_fp16,
      const ::video::vr_frame_meta_t &meta,
      int enc_div,
      bool has_game_mv
    );

    /**
     * @brief 取出最新計算完成之 vr::mv_codec 壓縮封包（含標頭；若觸發 auto_off 則為 12B host_off 標記）。
     */
    bool take(std::vector<uint8_t> &out_compressed, uint16_t &out_grid_w, uint16_t &out_grid_h, bool &out_host_off);

    /// 供單元測試檢查的單幀信心與 15s 自動停用判定純函式
    static bool is_low_confidence_frame(uint32_t total_cells, uint32_t active_cells, uint32_t low_conf_cells, uint32_t sum_resid_q8, uint32_t sum_speed_q8) noexcept;
    static double retry_cooldown_secs(int fail_streak) noexcept;

  private:
    struct cb_t {
      uint32_t src_w, src_h, roi_h, l2_w;
      uint32_t l2_h, l3_w, l3_h, l4_w;
      uint32_t l4_h, flags, pad0, pad1;
      float fv[4];
      float cyR, fu, tan_w, tan_h;
      float wvec[4];
    };
    struct down2_cb_t {
      uint32_t src_w, src_h, dst_w, dst_h;
    };

    bool ensure_targets(int src_w, int src_h, int roi_h);
    void log_stats_if_due(std::chrono::steady_clock::time_point now);

    vr_mv_session_cfg_t cfg_ {};
    ID3D11Device *dev_ = nullptr;
    ID3D11DeviceContext *ctx_ = nullptr;
    bool ready_ = false;
    bool auto_off_ = false;
    bool host_off_notice_pending_ = false;
    int fail_streak_ = 0;
    std::chrono::steady_clock::time_point auto_off_until_ {};
    std::chrono::steady_clock::time_point slow_since_ {};
    std::chrono::steady_clock::time_point first_run_tp_ {};
    std::chrono::steady_clock::time_point last_log_tp_ {};

    ID3D11ComputeShader *cs_luma_down4_ = nullptr;
    ID3D11ComputeShader *cs_down2_ = nullptr;
    ID3D11ComputeShader *cs_search_l4_ = nullptr;
    ID3D11ComputeShader *cs_refine_l3_ = nullptr;
    ID3D11ComputeShader *cs_filter_pack_ = nullptr;
    ID3D11SamplerState *samp_linear_ = nullptr;
    ID3D11Buffer *cb_ = nullptr;
    ID3D11Buffer *down2_cb_ = nullptr;

    int cur_src_w_ = 0, cur_src_h_ = 0, cur_roi_h_ = 0;
    uint32_t l2_w_ = 0, l2_h_ = 0, l3_w_ = 0, l3_h_ = 0, l4_w_ = 0, l4_h_ = 0;
    int cur_pair_ = 0;

    ID3D11Texture2D *l2_tex_ = nullptr;
    ID3D11ShaderResourceView *l2_srv_ = nullptr;
    ID3D11UnorderedAccessView *l2_uav_ = nullptr;

    ID3D11Texture2D *l3_tex_[2] = {};
    ID3D11ShaderResourceView *l3_srv_[2] = {};
    ID3D11UnorderedAccessView *l3_uav_[2] = {};

    ID3D11Texture2D *l4_tex_[2] = {};
    ID3D11ShaderResourceView *l4_srv_[2] = {};
    ID3D11UnorderedAccessView *l4_uav_[2] = {};

    ID3D11Texture2D *flow_l4_tex_ = nullptr;
    ID3D11ShaderResourceView *flow_l4_srv_ = nullptr;
    ID3D11UnorderedAccessView *flow_l4_uav_ = nullptr;

    ID3D11Texture2D *flow_l3_tex_ = nullptr;
    ID3D11ShaderResourceView *flow_l3_srv_ = nullptr;
    ID3D11UnorderedAccessView *flow_l3_uav_ = nullptr;

    ID3D11Buffer *out_mv_buf_ = nullptr;
    ID3D11UnorderedAccessView *out_mv_uav_ = nullptr;
    ID3D11Buffer *out_mv_staging_ = nullptr;

    ID3D11Buffer *stat_buf_ = nullptr;
    ID3D11UnorderedAccessView *stat_uav_ = nullptr;
    ID3D11Buffer *stat_staging_ = nullptr;

    bool have_prev_ = false;
    uint32_t prev_frame_id_ = 0;
    float prev_rot_[4] {0.0f, 0.0f, 0.0f, 1.0f};
    std::chrono::steady_clock::time_point prev_tp_ {};

    std::vector<int16_t> vx_scratch_, vy_scratch_;
    std::vector<uint8_t> lz4_scratch_;
    std::vector<uint8_t> pending_compressed_;
    uint16_t pending_grid_w_ = 0, pending_grid_h_ = 0;
    bool has_pending_ = false;
    std::mutex out_mtx_;

    uint64_t stat_frames_ = 0;
    uint64_t stat_low_conf_ = 0;
    uint64_t stat_bytes_ = 0;
    uint64_t stat_rot_skip_ = 0;
    uint64_t stat_gamemv_skip_ = 0;
    double stat_gpu_ms_sum_ = 0.0;
    double stat_gpu_ms_max_ = 0.0;
  };

}  // namespace platf::dxgi
