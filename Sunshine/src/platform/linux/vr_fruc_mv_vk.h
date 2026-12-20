/**
 * @file src/platform/linux/vr_fruc_mv_vk.h
 * @brief §VR-FRUC-SRV：Linux VR server 的協力向量（Vulkan compute，不綁廠商）。
 *
 * 網格、vr_mv_codec、信心門檻與 15 秒自動停用跟 Windows D3D11 版相同。
 * 來源是 VXR1 擷取環的 opaque fd。Pass 1 讀完來源才把 slot 還給遊戲，後面的金字塔跟 NVENC 重疊。
 */
#pragma once

#include "src/vr/vr_frame_meta.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace platf::vr_mv_vk {

  struct cfg_t {
    int mode = 1;
    int fps = 90;
    int tile_w = 0;
    int tile_h = 0;
    int fovea_pct = 100;
    int fovea_inset_u0 = 0;
    float tan_w = 3.2f;
    float tan_h = 3.2f;
    float cx_l = 0.5f;
    float cx_r = 0.5f;
    float cy_l = 0.5f;
    float cy_r = 0.5f;
    int test_delay_ms = 0;
    int test_delay_secs = 0;
  };

  class estimator_t {
  public:
    estimator_t();
    ~estimator_t();
    estimator_t(const estimator_t &) = delete;
    estimator_t &operator=(const estimator_t &) = delete;

    void configure(const cfg_t &cfg);

    /// §VR-MV-BUDGET：目前影像的目標碼率（kbps；≤0＝不知道，不限制向量流量）
    void set_video_kbps(int kbps);

    /// 吃掉三個 dup 過的 opaque fd（成功或失敗都會關掉）。layout：0＝左右並排，其他＝不計算。
    bool import_ring(int fds[3], const uint64_t sizes[3], uint32_t width, uint32_t height, uint32_t vk_format, int layout, const uint8_t uuid[16]);

    /// 對這個 slot 做亮度降採樣並等到完成。false＝這一張不算（呼叫端仍可編碼、仍要 release）。
    /// §VR-MV-HALF：enc_div ≤ 0＝這一張不估、不送（只在半速時才算的場次在全速期間）；上一張參考作廢，不碰 GPU。
    bool prepare_source(uint32_t slot, const video::vr_frame_meta_t &meta, int enc_div, bool has_game_mv, int enc_w, int enc_h);

    /// slot 已經 release 之後呼叫。送出金字塔剩下的 pass，跟編碼重疊。
    void dispatch_rest();

    /// §VR-MV-AFTER-SEND：影像封包送出前檢查這一張是否有工作要收尾（停用通知直接標 ready），沒有回 nullptr。
    std::shared_ptr<video::vr_game_mv_job_t> begin_job();

    /// §VR-MV-AFTER-SEND：影像封包送出後收尾（必要時補派發與 finish_rest）並把結果寫入 job（必標 ready 或 failed）。
    /// job 為 nullptr 時若有 rest_inflight 仍會收尾（統計、參考更新與自動停用不可略過）。
    void finish_job(const std::shared_ptr<video::vr_game_mv_job_t> &job);

    void shutdown();

  private:
    struct impl_t;
    impl_t *impl_ = nullptr;
  };

  /// 這台機器有沒有能跑的 Vulkan compute 與 opaque-fd 匯入。失敗就不要宣告能力位元。
  bool available();

}  // namespace platf::vr_mv_vk
