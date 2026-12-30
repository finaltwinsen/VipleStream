/**
 * @file src/platform/linux/linux_vr_pose.h
 * @brief 把 client 回送的 OpenXR 頭部姿態寫進 /dev/shm/viple-palvr-pose（PalVRPoseV1）。
 */
#pragma once

#include <cstdint>
#include <functional>

namespace platf::linux_vr {
  // 編排器進入 ACTIVE 時打開。0x5506 只有在這扇門開著時才寫檔。
  void set_tracking_open(bool open);
  bool tracking_is_open();

  // pos[3]、rot[4]（x,y,z,w）是 OpenXR。寫入前換成帕魯相機座標。frame_hint 用 sample_id。
  // 同一筆原始四元數另寫 /dev/shm/viple-openxr-head，給 in-tree OpenXR runtime 的 head_world。帕魯那份軸轉換不變。
  void publish_openxr_pose(const float pos[3], const float rot[4], uint32_t frame_hint);

  // runtime 在 xrEndFrame 用這一幀的 tick 蓋章。對到才回 true。
  bool read_stamped_pose(uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id, uint32_t &late_code);
  /// §VR-STAMP-EARLY：runtime 最新寫的那一筆戳記的 tick（還沒有戳記、或讀到一半在寫回 0）。診斷與「還沒寫」的判斷用。
  uint64_t latest_stamp_tick();

  // ── 整筆追蹤與協商結果（給 in-tree OpenXR runtime 的手把與視角）──────────────────────────
  // 檔案放在「擷取 socket 所在的目錄」（每個 server 實例各自一份，版面見 tools/linux_vr/runtime/viple_xr_track.h）：
  // tracking（server 寫）、stamp 與 haptic（runtime 寫）。read_stamped_pose 讀的也是這個目錄的 stamp。

  /// 一筆 0x5506。pose 指向 3 個 52 B 的姿態（HMD、左、右），input 指向 2 個 24 B 的輸入（左、右），
  /// 版面與 VIPLE_VR_POSE／VIPLE_VR_CONTROLLER_INPUT 相同。時間是 platf::vr_clock_ticks()（Linux＝CLOCK_MONOTONIC ns）。
  struct full_sample_t {
    uint32_t sample_id = 0;
    uint16_t space_epoch = 0;
    uint8_t flags = 0;
    uint32_t predict_ns = 0;
    int64_t pose_time_ns = 0;  ///< 姿態預測到的時刻
    int64_t arrival_ns = 0;
    const void *pose = nullptr;
    const void *input = nullptr;
  };
  void publish_tracking_sample(const full_sample_t &sample);

  /// §VR-DUAL-AUTO：sample_id 那一筆樣本被主機發布給 runtime 的時刻（runtime 時鐘 ns，
  /// 同 arrival_ns 的時間軸）。發布時記在主機端最近的環裡（寫進共享區成功才記），
  /// 找不到（0、已被擠掉、超過 2 秒、換過場次）回 false。擷取端用它算這一張的延遲
  /// （起點＝姿態發布），對不到的張不列入。
  bool tracking_published_ns(uint32_t sample_id, int64_t &published_ns);

  /// 協商到的視角（每眼 left、right、up、down 的 tan，正值）與眼距。場次開始後寫一次。
  struct session_cfg_t {
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    uint32_t hz = 0;
    float fov_tan[2][4] {};
    float ipd_m = 0.063f;
    uint16_t play_w_cm = 0;  ///< §VR-PLAYAREA-LINUX：頭盔的活動範圍（公分）；0＝client 沒給
    uint16_t play_d_cm = 0;
  };
  /// set_tracking_open(true) 之後、還沒寫過協商結果時回 true。
  bool session_config_wanted();
  void publish_session_config(const session_cfg_t &cfg);

  /// runtime 寫回的震動。device 1 左、2 右；已夾值（≤ 2 s、0–1000 Hz、0–1）並限速（每手 ≤ 200 則/s）。
  /// 讀取執行緒只在追蹤開著時跑；handler 在那條執行緒上呼叫。
  /// §VR-DUAL-TILES：最新一筆視線（0x5506 的 gaze 欄位，原樣存著；判斷有不有效由使用端做）。
  struct gaze_sample_t {
    bool present = false;  ///< 這筆追蹤帶了 VIPLE_VR_TRK_GAZE
    float yaw = 0.0f;  ///< 弧度（tan(yaw) 向右為正）
    float pitch = 0.0f;  ///< 弧度（tan(pitch) 向上為正）
    uint8_t conf = 0;
    uint16_t age_ms = 0;  ///< 頭盔端回報的樣本年齡
    int64_t arrival_ns = 0;  ///< server 收到的時刻（platf::vr_clock_ticks()）；0＝還沒有
  };
  void publish_gaze(const gaze_sample_t &gaze);
  /// 拿最新一筆（沒有過就回 false）
  bool latest_gaze(gaze_sample_t &out);

  // ── §VR-RT-PACE（2026-12-20）：指揮 runtime 的虛擬 vsync（規則在 tools/linux_vr/runtime/viple_xr_pace.h）──
  // vr::bridge 的 set_pacing_ppm／set_pacing_step／send_set_refresh／refresh_capable／live_refresh_mhz 在我們自己 runtime
  // 的場次轉到這裡（SteamVR 的場次照舊送 driver）。每場 set_tracking_open(true) 時歸零。任何執行緒

  /// LATCH 的頻率修正（±350 ppm；正＝週期變長）。取消還沒結束的 burst
  void pace_ppm(int32_t ppm);
  /// 定時 burst：先用 burst_ppm（±5000），burst_us（≤ 2 s）之後 runtime 自己回到 base_ppm
  void pace_step(int32_t base_ppm, int32_t burst_ppm, uint32_t burst_us);
  /// 現在該用的修正（burst 期間是 burst 值）
  int32_t pace_ppm_now();
  /// 要求 runtime 換更新率（mHz）；0＝回到協商的值。@return 寫得進共享區為 true（runtime 有沒有照做看 pace_live_mhz）
  bool pace_request_refresh(uint32_t mhz);
  /// 這一場接上過認得指令的 runtime（遊戲還沒接上、或是舊的 runtime 時是 false）。遊戲卡在讀取時仍是 true：恢復後一定照做
  bool pace_runtime_ready();
  /// 每幾格放行一次 xrWaitFrame（0/1＝每格照舊、2＝每兩格一次）。值沒變就不重寫共享區（呼叫端可以每張影像用目前想要的值呼叫）；
  /// 場次中途 pace_open 清掉的值也會在下一張補寫。@return 此刻共享區已是這個值為 true；沒有場次在跑為 false
  bool pace_set_stride(uint32_t stride);
  /// 目前寫給 runtime 的更新率要求（mHz）；0＝這一次 set_tracking_open(true) 之後沒有要求過
  uint32_t pace_requested_mhz();
  /// runtime 回報已經套用的更新率（mHz）；0＝還沒套用最新的要求，或這一場沒有要求過
  uint32_t pace_live_mhz();

  using haptic_fn =std::function<void(uint32_t device, uint32_t duration_us, float frequency_hz, float amplitude, int64_t time_ns)>;
  void set_haptic_handler(haptic_fn fn);
}  // namespace platf::linux_vr
