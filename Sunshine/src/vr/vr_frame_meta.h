/**
 * @file src/vr/vr_frame_meta.h
 * @brief VipleStream 2.0 §VR：一幀的 VR metadata（平台中立的 POD）。
 *
 * M1b S1-03：原本定義在 video.h。platform/common.h 的 img_t 要掛
 * std::optional<video::vr_frame_meta_t>（需要完整型別），而 video.h 本身 include
 * platform/common.h，留在 video.h 會形成 include 循環，所以搬到這個獨立的小 header。
 *
 * 規則：
 *   - 只依賴標準函式庫；**不可** include video.h、platform/common.h 或任何平台 header
 *     （Windows／Linux／macOS 共用，Linux 建置也會編到）。
 *   - 保留 namespace video，既有使用者（video.cpp、stream.cpp）不必改名。
 *   - 新欄位只加在尾端、一律用 default member initializer（不變式 4），
 *     既有的 `vr_frame_meta_t vr_meta {};` 等初始化點不必改。
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <vector>

// local includes
#include "vr_host_phase.h"

namespace video {

  struct vr_game_mv_job_t;  // src/vr/vr_game_mv_job.h

  /**
   * @brief §VR-GAME-MV（M-MV1）：配對到的遊戲內動態向量（MV）與深度中繼資訊。
   */
  struct vr_game_mv_meta_t {
    uint64_t mv_frame_id = 0;  // 遊戲端單調遞增幀號
    int64_t game_present_qpc = 0;  // 遊戲端 on_present QPC
    uint16_t grid_w = 0;  // 雙眼並排、實際傳送的網格總寬（codec v2：1/16）
    uint16_t grid_h = 0;  // 實際傳送的網格高度
    uint8_t k_step = 1;  // 跨越的遊戲幀數 K_step（1..4）
    uint16_t gain_q10 = 0;  // §VR-GAME-MV-GAIN：乘在位移上的倍數 ×1024（0＝未知）；送給頭盔（HUD 保護的比對要用）
    uint8_t flags = 0;  // 壓縮流 flags（b0: hasDepth, b1: reset, b2: headRotSubtracted）
    uint32_t desc_flags = 0;  // vrmv_desc_t.flags（VRMV_F_*）
    bool repeat_marker = false;  // §VR-GAMEMV-HOLD：這一張是重送的舊遊戲幀（already_used），送 12 B 標頭標記
  };

  /**
   * @brief VipleStream 2.0 §VR：一幀的 VR metadata（encode 執行緒填、videoBroadcast 執行緒
   *        組 24 B 的 0x81 header）。POD，一般 session 永遠是全 0。
   *
   * M1b 起 pcvr 的擷取端（display_vr_t）也會把 driver frame descriptor 的內容填進
   * `platf::img_t::vr`；一般 session 的 `img_t::vr` 永遠是 nullopt。
   */
  struct vr_frame_meta_t {
    bool valid = false;  // 帶了收到的 tracking 樣本（POSE_VALID|ECHO_MATCHED）
    uint32_t echoSampleId = 0;  // 0 = 沒有樣本
    float pos[3] = {};  // HMD 位置（公尺）
    float rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};  // HMD 四元數 x, y, z, w
    uint8_t flags = 0;  // VIPLE_VR_FF_*（REFRESH_DONE 以外；那個由 wave_done 決定）
    bool in_wave = false;  // 屬於一波 intra refresh（frameType = 4；ref_invalidated 時是 5）
    bool wave_start = false;  // wave 的第一幀：videoBroadcast 看到就送 REFRESH_START
    bool wave_done = false;  // wave 的最後一幀：vrFlags 加 VIPLE_VR_FF_REFRESH_DONE
    bool ref_invalidated = false;  // §VR-RFI：這一張是作廢參考之後的第一張（frameType = 5）；編碼器臨時改送 IDR 時以 IDR 為準
    uint8_t wave_len = 0;  // wave 長度（REFRESH_START.frameCnt）
    uint8_t wave_reason = 0;  // VIPLE_VR_REFRESH_*

    // ── M1b S1-03 新增（尾端、default member initializer）────────────────
    // 只有 pcvr（display_vr_t）會從 driver 的 frame descriptor（vr_ipc_abi.h 的
    // vripc_frame_desc_t）填入；M1a stub 與一般 session 一律維持 0。
    // 這些欄位不改變 0x81 header 的線上格式（stream.cpp 只挑需要的欄位組 24 B）。
    uint8_t layout_epoch = 0;  // 眼睛配置 epoch（= 本 generation config 的值；0x81 的 layoutEpoch 由此取）
    uint16_t space_epoch = 0;  // 空間 epoch（space-delta／recenter 換代時遞增）
    uint64_t frame_id = 0;  // driver descriptor 的 frame_id（單調遞增，用來算 skipped／連續性）
    int64_t present_qpc = 0;  // driver Present() 進入時的時鐘 tick（platf::vr_clock_ticks() 時基；Windows = raw QPC）
    // §VR-GAZE-FOVEA：注視點渲染資訊（由 driver frame descriptor 帶出）
    bool foveated = false;
    float fovea_centre[2][2] = {{0.5f, 0.5f}, {0.5f, 0.5f}};

    // ── §VR-GAME-MV（M-MV1）：配對到的遊戲內動態向量與深度（選填；M-MV2 才送出）──
    // 壓縮在背景執行緒做，送出端先 wait_ready（vr_game_mv_job.h）；這裡只放不完整型別，一般 session 不 include 它
    std::shared_ptr<vr_game_mv_job_t> game_mv {};
    vr_game_mv_meta_t game_mv_meta {};

    // §PALVR-DIRECT：這一幀還沒有任何姿態（PALVR_FRM_POSE_NONE）。預設 false。
    // 為 true 時封包改走 8 B short header，不送 0x81。smallest-three 無法表示長度 0 的四元數，
    // 全 0 解開會變成單位四元數，client 會拿去重投影。
    // captureSource 0／1 不會設它，0x81／0x82 的位元組與沒有這個欄位時相同。
    bool pose_none = false;

    // §PALVR-DIRECT 第 2 期：這一幀的 engine_frame_seq（與 vrmv_desc_t.reserved1[0] 同一個 Present 計數）。
    // 描述符給 0 就是不知道。只加在尾端，captureSource 0／1 維持 0，不進 0x81。
    uint64_t engine_frame_seq = 0;

    // §PALVR-LATE-MV：送出時 MV 仍是 seq_pending。廣播端用幀號登記晚到補送，色幀本身已經走了。
    // 預設 false。captureSource 0／1 不設，0x81／T_MV 的位元組與沒有這個欄位時相同。
    bool mv_seq_pending = false;

    // §VR-LATCH-ONTIME：這一張從不從 host 虛擬 vsync 的格線上開始（只有走自己 runtime 的場次知道；其他恆為 unknown）。
    // 廣播端依幀號登記給 LATCH 控制器，不進 0x81
    ::vr::host_phase::phase_e host_phase = ::vr::host_phase::phase_e::unknown;

    // §VR-GPU-PRIO-AUTO：frame_timestamp（Present）到這一張可以用（driver 的 GPU 做完）多久。SteamVR 路徑才有；
    // runtime 路徑的 frame_timestamp 本來就是可以用的時刻，維持 0。只給廣播端扣掉遊戲自己的繪圖時間，不進封包
    int64_t present_to_ready_ns = 0;

    // §VR-DUAL-AUTO：這一張回聲姿態（echoSampleId）的樣本被主機收到／發布的時刻，vr_clock 的
    // 奈秒時間軸（SteamVR 路徑＝qpc_ticks_to_ns(發布進 tracking ring 的 QPC)；runtime 路徑＝
    // publish_tracking_sample 的時刻，runtime 的 ns 換成同一條時間軸，見 vr_dualgpu_latency.h）。
    // 0＝沒有對到姿態或查不到發布時刻：這一張不列入延遲統計。只給本機量測用，不進 0x81。
    int64_t echo_published_ns = 0;
  };

}  // namespace video
