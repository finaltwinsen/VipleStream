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
#include "src/vr/vr_mv_budget.h"
#include "src/vr/vr_mv_dual.h"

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
    float ipd_m = 0.063f;  ///< 兩眼距離（公尺）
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

    /// §VR-MV-BUDGET：目前影像的目標碼率（kbps；≤0＝不知道，不限制向量流量）。編碼執行緒每張呼叫
    void set_video_kbps(int kbps) noexcept {
      video_kbps_ = kbps;
    }

    /// §VR-MODES（2026-12-05）：driver 現在的出幀率（Hz；≤0＝用開場的 cfg_.fps）。場次中途把更新率從 144 降到 90 再半速時，
    /// 兩張之間本來就隔 22 ms；照開場的 144 Hz 算（一張 13.9 ms）會被當成「跟不上」，15 秒後自動停用。編碼執行緒每張呼叫
    void set_live_fps(int fps) noexcept {
      live_fps_ = fps;
    }

    /**
     * @brief 在 convert() 上僅暫存這一幀的幾何／姿態／SRV 指標，不立即做 compute 或 readback（待 NVENC 送出後並行執行）。
     */
    void stage(
      ID3D11ShaderResourceView *src_srv,
      int width,
      int height,
      bool is_fp16,
      const ::video::vr_frame_meta_t &meta,
      int enc_div,
      bool has_game_mv
    );

    /**
     * @brief §VR-MV-HALF：這一張不估、不送（只要「半速時的向量」的場次在全速期間，每張呼叫這個取代 stage）。
     *
     * 不碰 GPU。把上一張參考與計時基準作廢、丟掉還沒取走的結果：之後第一次 stage() 沒有參考，只送歸零標記，
     * 不會拿全速時期的舊影像當參考。10 秒統計行照樣印（frames＝0、mv_kbps＝0，尾端多 half_idle＝這 10 秒閒置的張數）。
     */
    void idle();

    /**
     * @brief 派發先前 stage() 暫存的 D3D11 compute Pass 1..5 與 staging CopyResource，並立即 Flush 推給 GPU 並行執行。
     */
    void dispatch_staged();

    /**
     * @brief 讀回已派發之 staging 結果、檢查信心門檻、LZ4 編碼成 vr::mv_codec 並更新統計。
     */
    void finish_staged();

    /**
     * @brief 同步一次執行 stage + dispatch_staged + finish_staged（供測試或非並行路徑使用）。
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
     * @brief §VR-MV-AFTER-SEND：影像封包送出前檢查這一張是否有工作要收尾（已 stage／dispatch、停用通知、或殘留結果）。
     *        有就回傳 pending 工作（停用通知直接標 ready），沒有回 nullptr。
     */
    std::shared_ptr<::video::vr_game_mv_job_t> begin_job();

    /**
     * @brief §VR-MV-AFTER-SEND：影像封包送出後收尾（必要時補 dispatch／finish_staged）並把結果寫入 job（標 ready 或 failed）。
     *        任何路徑都一定會把 pending 工作標成 ready 或 failed；job 為 nullptr 也會收掉已 dispatch 的工作。
     */
    void finish_job(const std::shared_ptr<::video::vr_game_mv_job_t> &job);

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
      float eye_move[2][4];  ///< §VR-MV-PARALLAX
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
    ::vr::mv_dual::late_window_t late_win_;  ///< §VR-MV-AFTER-SEND：向量趕不上影像送出的比例
    std::chrono::steady_clock::time_point first_run_tp_ {};
    std::chrono::steady_clock::time_point retry_tp_ {};  ///< §REVIEW-1203 #44：最近一次冷卻後重試的時間
    std::chrono::steady_clock::time_point last_slow_tp_ {};  ///< §REVIEW-1203 #44：最近一張超出預算的時間
    std::chrono::steady_clock::time_point last_log_tp_ {};

    ID3D11ComputeShader *cs_luma_down4_ = nullptr;
    ID3D11ComputeShader *cs_down2_ = nullptr;
    ID3D11ComputeShader *cs_search_l4_ = nullptr;
    ID3D11ComputeShader *cs_refine_l3_ = nullptr;
    ID3D11ComputeShader *cs_filter_pack_ = nullptr;
    ID3D11ComputeShader *cs_filter_pack_l3_ = nullptr;
    ID3D11SamplerState *samp_linear_ = nullptr;
    ID3D11Buffer *cb_ = nullptr;
    ID3D11Buffer *down2_cb_ = nullptr;

    ID3D11Query *ts_disjoint_[3] = {};
    ID3D11Query *ts_begin_[3] = {};
    ID3D11Query *ts_end_[3] = {};
    uint8_t ts_pending_[3] = {};
    int ts_slot_ = 0;

    int cur_src_w_ = 0, cur_src_h_ = 0, cur_roi_h_ = 0;
    uint32_t l2_w_ = 0, l2_h_ = 0, l3_w_ = 0, l3_h_ = 0, l4_w_ = 0, l4_h_ = 0;
    uint32_t out_w_ = 0, out_h_ = 0;
    bool use_l3_ = false;
    int cur_pair_ = 0;

    bool staged_ = false;
    bool dispatched_ = false;
    ID3D11ShaderResourceView *staged_srv_ = nullptr;
    int staged_w_ = 0;
    int staged_h_ = 0;
    bool staged_is_fp16_ = false;
    ::video::vr_frame_meta_t staged_meta_ {};
    int staged_enc_div_ = 1;
    int live_fps_ = 0;  ///< §VR-MODES：見 set_live_fps
    bool staged_has_game_mv_ = false;
    std::chrono::steady_clock::time_point staged_now_ {};
    bool dispatched_pair_ok_ = false;
    ::video::vr_frame_meta_t dispatched_meta_ {};
    int dispatched_enc_div_ = 1;
    std::chrono::steady_clock::time_point dispatched_now_ {};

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
    ::vr::mv_dual::ref_t prev_ref_;  ///< 上一張的頭部姿態（有沒有上一張看 have_prev_）
    std::chrono::steady_clock::time_point prev_tp_ {};

    int video_kbps_ = 0;  ///< §VR-MV-BUDGET
    ::vr::mv_budget::controller_t budget_;
    uint32_t stat_level_switches_ = 0;  ///< 上一次印 10 秒統計時的累計換級次數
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
    uint64_t stat_half_idle_ = 0;  ///< §VR-MV-HALF：這 10 秒內 idle() 的張數
    double stat_wait_ms_sum_ = 0.0;
    double stat_pack_ms_sum_ = 0.0;
    double stat_cpu_ms_sum_ = 0.0;
    double stat_cpu_ms_max_ = 0.0;
    double stat_gpu_q_ms_sum_ = 0.0;
    double stat_gpu_q_ms_max_ = 0.0;
    uint64_t stat_gpu_q_n_ = 0;
  };

}  // namespace platf::dxgi
