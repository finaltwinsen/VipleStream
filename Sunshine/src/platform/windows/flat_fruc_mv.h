/**
 * @file src/platform/windows/flat_fruc_mv.h
 * @brief §FLAT-FRUC-SRV：平面串流 server 協力補幀——在編碼前用擷取到的原始畫面算動態向量（D3D11 compute，任何廠商的 GPU）。
 *
 * 流程（全部在編碼裝置自己的 immediate context、編碼執行緒上）：
 *   convert() 畫完 NV12 之後呼叫 run(擷取畫面的 SRV)：亮度金字塔 → L3 窮舉 → L2／L1 細化 → 次像素 → 3x3 中位數併格＋量化
 *   → 複製到 staging。
 *   NVENC 送出這一張、還在硬體編碼時呼叫 take()（video.cpp §FLAT-MV-OVERLAP；其他編碼器在編碼完成後）：
 *   Map staging（通常 GPU 早就做完）→ MED 預測＋Exp-Golomb（flat_mv_wire.h）→ SEI NAL，接在同一張的 AU 尾端。
 * shader：src_assets/windows/assets/shaders/directx/flat_mv_cs.hlsl（執行時編譯，跟其他轉換 shader 一樣）。
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

#include <d3d11.h>

#include "src/flat_fruc_gpu_policy.h"
#include "src/flat_mv_layout.h"
#include "src/fruc_srv_auto_off.h"

namespace platf::dxgi {

  class flat_mv_estimator_t {
  public:
    ~flat_mv_estimator_t();

    /// codec：0＝H.264、1＝HEVC、2＝AV1；cell_log2：4＝16 px、5＝32 px；
    /// fps：這一場主機的目標出幀率（自動停用的每幀預算＝1000/fps）；
    /// test_delay_ms／test_delay_secs：診斷用（模擬慢主機；0＝關閉，secs>0＝只在前 N 秒加延遲）。
    /// content_paced：擷取是事件驅動（節拍由內容決定）時為 true，自動停用不看出幀間隔（§REVIEW-1203 #5）。
    /// gpu_integrated：內顯時為 true（§FLAT-FRUC-SRV-IGPU）。成本超支先加粗格子，最粗仍超支才停用。
    /// open_fps：這一場開場的幀率（§FRUC-SRV-FULL-RATE；0＝不知道＝一直算）。編碼器在全幀期間重建時 fps 已經是全幀，這裡就要停。
    void configure(int codec, int cell_log2, int fps = 60, int test_delay_ms = 0, int test_delay_secs = 0, bool content_paced = false, bool gpu_integrated = false, int open_fps = 0) {
      codec_ = codec;
      cell_log2_ = cell_log2;
      fps_ = fps > 0 ? fps : 60;
      open_fps_ = open_fps;
      suspended_ = fruc_srv_auto::full_rate_suspend(open_fps_, fps_);
      content_paced_ = content_paced;
      gpu_integrated_ = gpu_integrated;
      test_delay_ms_ = test_delay_ms > 0 ? test_delay_ms : 0;
      test_delay_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(test_delay_secs > 0 ? test_delay_secs : 0);
      test_delay_secs_ = test_delay_secs;
      // 同一個 estimator 重配（同一尺寸沿用資源）時也要保留實際尺寸的縮圖級判斷；還沒量到尺寸就等 ensure_size
      halfpel_gate_.reset((src_w_ > 0 && src_h_ > 0) ? flat_mv_halfpel::geometry_ok(half_, src_w_, src_h_) : true);
      halfpel_frame_ = false;
    }

    /// §FRUC-SRV-FPS（2026-12-18）：串流中改了主機目標出幀率（client 0x5504，編碼器就地改、沒有重建）。
    /// 每幀預算跟著換，量測窗與暖機重來（退避級數保留）。display_vram.cpp 的 convert() 每張呼叫，沒變就不做事。
    /// §FRUC-SRV-FULL-RATE：client 改收完整幀率（不補幀了）時停算，回到開場的幀率再從靜止開始。
    void set_fps(int fps);

    /// §FLAT-MV-LAYOUT：設定編碼輸出影像尺寸與螢幕旋轉（0／1／2／3＝順時針 0／90／180／270 度；DXGI rotation − 1，UNSPECIFIED 當 0）。
    void set_output(int enc_w, int enc_h, int rotation);

    /// 編碼裝置的 device／context。shader 編譯失敗時回傳 false，之後 run()／take() 都不做事（場次照常、client 自己退回）
    bool init(ID3D11Device *device, ID3D11DeviceContext *ctx);

    /// convert() 每畫一張新畫面呼叫一次。linear_in＝擷取格式是 fp16 線性（HDR）
    void run(ID3D11ShaderResourceView *capture_srv, int src_w, int src_h, bool linear_in);

    /// 編碼完成後呼叫：把這一張的 SEI NAL（含起始碼）放進 nal。沒有新畫面時給「靜止」標記。回傳 false＝不附加（停算期間一律不附）
    bool take(std::vector<uint8_t> &nal);

    bool ok() const {
      return ok_;
    }

    /// §FLAT-FRUC-SRV-AUTO：主機自己量到向量計算太慢而停用（client 會收到 host_off 狀態，改收完整幀率；舊 client 退回自己的補幀）。
    bool auto_disabled() const {
      return auto_off_;
    }

  private:
    bool ensure_size(int src_w, int src_h);
    void release_sized();
    void update_layout();
    void log_stats();
    void reset_stats();
    void restart_field();
    void monitor_after_take(double pack_ms, double wait_ms, double interval_ms);
    void emit_host_off(std::vector<uint8_t> &nal);
    void set_auto_off(uint8_t reason, double gpu_ms, double cpu_ms, double budget_ms, int load_pct);
    void reset_window();

    struct level_t {
      ID3D11Texture2D *tex[2] = {};
      ID3D11ShaderResourceView *srv[2] = {};
      ID3D11UnorderedAccessView *uav[2] = {};
      int w = 0;
      int h = 0;
    };

    ID3D11Device *dev_ = nullptr;
    ID3D11DeviceContext *ctx_ = nullptr;
    ID3D11ComputeShader *cs_luma_ = nullptr;
    ID3D11ComputeShader *cs_down_ = nullptr;
    ID3D11ComputeShader *cs_search_ = nullptr;
    ID3D11ComputeShader *cs_refine_ = nullptr;
    ID3D11ComputeShader *cs_final_ = nullptr;
    ID3D11ComputeShader *cs_pack_ = nullptr;
    ID3D11Buffer *cb_ = nullptr;
    ID3D11SamplerState *samp_ = nullptr;  // §FLAT-MV-GATHER：GatherRed 用的點取樣＋CLAMP 取樣器

    level_t lv_[4];  // L1（1/2）、L2（1/4）、L3（1/8）、L4（1/16）；§FLAT-MV-HALF 時都是縮過那張的比例
    // §FLAT-MV-HALF：縮一半的亮度圖（只有這一張用得到，不留上一張）。沒縮時不建
    ID3D11Texture2D *half_tex_ = nullptr;
    ID3D11ShaderResourceView *half_srv_ = nullptr;
    ID3D11UnorderedAccessView *half_uav_ = nullptr;
    // 向量（估計器那張圖的像素；half_ 時一格＝原始畫面兩個像素，量化時換回來）：[0]＝L4（1/16 網格）、[1]～[3]＝L3／L2／L1（1/8 網格）、[4]＝次像素
    ID3D11Texture2D *vec_tex_[5] = {};
    ID3D11ShaderResourceView *vec_srv_[5] = {};
    ID3D11UnorderedAccessView *vec_uav_[5] = {};
    ID3D11Texture2D *cost_tex_ = nullptr;
    ID3D11UnorderedAccessView *cost_uav_ = nullptr;
    ID3D11Texture2D *q_tex_ = nullptr;
    ID3D11UnorderedAccessView *q_uav_ = nullptr;
    ID3D11Texture2D *q_staging_ = nullptr;
    // §FLAT-FRUC-SRV-AUTO：L1 殘差（信心判斷用）。cs_refine 寫在 cost_tex_，跟 q 一起複製到 staging。
    ID3D11Texture2D *cost_staging_ = nullptr;

    // GPU 計時（server 端成本）
    ID3D11Query *ts_disjoint_[3] = {};
    ID3D11Query *ts_begin_[3] = {};
    ID3D11Query *ts_end_[3] = {};
    int ts_slot_ = 0;
    int ts_pending_[3] = {};

    bool ok_ = false;
    int codec_ = 1;
    int cell_log2_ = 4;
    // §FLAT-FRUC-SRV-IGPU：內顯時成本超支先加粗格子，最粗（64 px）仍超支才自動停用。
    bool gpu_integrated_ = false;
    bool half_ = false;  ///< §FLAT-MV-HALF：先縮一半再估（內顯，或畫面比 2560×1440 大）
    flat_fruc_gpu::est_plan_t est_ {};
    int src_w_ = 0;
    int src_h_ = 0;
    int g8w_ = 0;  // 1/8 網格（half_ 時是縮過那張的 1/8）
    int g8h_ = 0;
    int g16w_ = 0;  // 1/16 網格（L4 窮舉）
    int g16h_ = 0;
    int gw_ = 0;  // 輸出網格
    int gh_ = 0;
    int cur_ = 0;  // 這一張用的金字塔
    int have_prev_ = 0;  // 0＝沒有上一張；1＝有
    bool fresh_ = false;  // run() 之後還沒 take()
    bool fresh_reset_ = false;

    std::vector<int16_t> qx_;
    std::vector<int16_t> qy_;
    std::vector<int16_t> out_qx_;
    std::vector<int16_t> out_qy_;
    std::vector<uint8_t> body_;
    int enc_w_ = 0;
    int enc_h_ = 0;
    int rotation_ = 0;
    flat_mv_layout::layout_t layout_ {};

    // 10 秒統計
    std::chrono::steady_clock::time_point stat_t0_ {};
    bool stat_logged_ = false;  ///< §LOG-TRIM：這一場印過統計行了（第一行 10 秒就印）
    uint32_t st_frames_ = 0;
    uint32_t st_static_ = 0;
    uint64_t st_bytes_ = 0;
    double st_gpu_ms_ = 0;
    uint32_t st_gpu_n_ = 0;
    double st_cpu_ms_ = 0;
    double st_wait_ms_ = 0;  ///< §FLAT-MV-OVERLAP：take() 裡等 GPU（Map staging）的時間
    double st_zero_ = 0;
    uint32_t st_low_conf_ = 0;
    double st_resid_ = 0;

    // §FLAT-FRUC-SRV-AUTO：體驗優先的自動停用（看量到的成本與出幀間隔，不看硬體型號）。
    bool auto_off_ = false;
    uint8_t auto_reason_ = 0;
    double auto_gpu_ms_ = 0;
    double auto_cpu_ms_ = 0;
    double auto_budget_ms_ = 16.6667;
    int auto_load_pct_ = 0;
    // §FRUC-SRV-AUTO-SPLIT：每秒窗口的判斷（成本超標／來源慢分開計數、退避 60／180／300）在 fruc_srv_auto_off.h
    fruc_srv_auto::flat_monitor_t mon_;
    bool mem_checked_ = false;  ///< §FRUC-SRV-HOPELESS：這一場查過行程記住的結果了（知道畫面尺寸之後查一次）
    std::chrono::steady_clock::time_point auto_retry_at_ {};
    std::chrono::steady_clock::time_point mon_t0_ {};
    std::chrono::steady_clock::time_point last_take_ {};
    bool have_last_take_ = false;
    bool last_take_fresh_ = false;
    bool content_paced_ = false;
    double mon_cost_sum_ = 0;
    uint32_t mon_cost_n_ = 0;
    double mon_interval_sum_ = 0;
    uint32_t mon_interval_n_ = 0;
    std::vector<float> mon_costs_;  // 這一秒的每幀成本（算 p95）
    double latest_gpu_ms_ = 0;
    int fps_ = 60;
    int open_fps_ = 0;  ///< §FRUC-SRV-FULL-RATE：開場的幀率（0＝不知道）
    bool suspended_ = false;  ///< client 正在收完整幀率：不算、不附、不記監測。跟 auto_off_ 各自獨立，停算優先
    int test_delay_ms_ = 0;
    int test_delay_secs_ = 0;
    std::chrono::steady_clock::time_point test_delay_until_ {};
    uint32_t stat_frames_ = 0;  // 場次開始累計（給「已穩定 N 秒」判斷）

    // 上一張的量化向量（算時間差；信心判斷用）
    std::vector<int16_t> prev_qx_, prev_qy_;
    int prev_gw_ = 0, prev_gh_ = 0;
    // §FLAT-MV-HALFPEL：半格候選的來源尺寸／每秒預算閘門，與這一張是否走半格（決定 step_q3）
    flat_mv_halfpel::gate_t halfpel_gate_;
    bool halfpel_frame_ = false;
  };

}  // namespace platf::dxgi
