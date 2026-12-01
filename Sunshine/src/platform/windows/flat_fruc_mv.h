/**
 * @file src/platform/windows/flat_fruc_mv.h
 * @brief §FLAT-FRUC-SRV：平面串流 server 協力補幀——在編碼前用擷取到的原始畫面算動態向量（D3D11 compute，任何廠商的 GPU）。
 *
 * 流程（全部在編碼裝置自己的 immediate context、編碼執行緒上）：
 *   convert() 畫完 NV12 之後呼叫 run(擷取畫面的 SRV)：亮度金字塔 → L3 窮舉 → L2／L1 細化 → 次像素 → 3x3 中位數併格＋量化
 *   → 複製到 staging。
 *   編碼完成、封包送出前呼叫 take()：Map staging（通常 GPU 早就做完）→ MED 預測＋Exp-Golomb（flat_mv_wire.h）→ SEI NAL。
 * shader：src_assets/windows/assets/shaders/directx/flat_mv_cs.hlsl（執行時編譯，跟其他轉換 shader 一樣）。
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

#include <d3d11.h>

namespace platf::dxgi {

  class flat_mv_estimator_t {
  public:
    ~flat_mv_estimator_t();

    /// codec：0＝H.264、1＝HEVC、2＝AV1；cell_log2：4＝16 px、5＝32 px
    void configure(int codec, int cell_log2) {
      codec_ = codec;
      cell_log2_ = cell_log2;
    }

    /// 編碼裝置的 device／context。shader 編譯失敗時回傳 false，之後 run()／take() 都不做事（場次照常、client 自己退回）
    bool init(ID3D11Device *device, ID3D11DeviceContext *ctx);

    /// convert() 每畫一張新畫面呼叫一次。linear_in＝擷取格式是 fp16 線性（HDR）
    void run(ID3D11ShaderResourceView *capture_srv, int src_w, int src_h, bool linear_in);

    /// 編碼完成後呼叫：把這一張的 SEI NAL（含起始碼）放進 nal。沒有新畫面時給「靜止」標記。回傳 false＝不附加
    bool take(std::vector<uint8_t> &nal);

    bool ok() const {
      return ok_;
    }

  private:
    bool ensure_size(int src_w, int src_h);
    void release_sized();
    void log_stats();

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

    level_t lv_[4];  // L1（1/2）、L2（1/4）、L3（1/8）、L4（1/16）
    // 向量（全解析度像素）：[0]＝L4（1/16 網格）、[1]～[3]＝L3／L2／L1（1/8 網格）、[4]＝次像素
    ID3D11Texture2D *vec_tex_[5] = {};
    ID3D11ShaderResourceView *vec_srv_[5] = {};
    ID3D11UnorderedAccessView *vec_uav_[5] = {};
    ID3D11Texture2D *cost_tex_ = nullptr;
    ID3D11UnorderedAccessView *cost_uav_ = nullptr;
    ID3D11Texture2D *q_tex_ = nullptr;
    ID3D11UnorderedAccessView *q_uav_ = nullptr;
    ID3D11Texture2D *q_staging_ = nullptr;

    // GPU 計時（server 端成本）
    ID3D11Query *ts_disjoint_[3] = {};
    ID3D11Query *ts_begin_[3] = {};
    ID3D11Query *ts_end_[3] = {};
    int ts_slot_ = 0;
    int ts_pending_[3] = {};

    bool ok_ = false;
    int codec_ = 1;
    int cell_log2_ = 4;
    int src_w_ = 0;
    int src_h_ = 0;
    int g8w_ = 0;  // 1/8 網格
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
    std::vector<uint8_t> body_;

    // 10 秒統計
    std::chrono::steady_clock::time_point stat_t0_ {};
    uint32_t st_frames_ = 0;
    uint32_t st_static_ = 0;
    uint64_t st_bytes_ = 0;
    double st_gpu_ms_ = 0;
    uint32_t st_gpu_n_ = 0;
    double st_cpu_ms_ = 0;
    double st_zero_ = 0;
  };

}  // namespace platf::dxgi
