/**
 * @file src/platform/windows/palvr_bridge_win.h
 * @brief §PALVR 直接提交的 Windows bridge。只在 _WIN32 底下 include。
 *
 * 管線、共享記憶體、三張貼圖與兩支 fence 的擁有者。display_palvr 來這裡取畫面，
 * stream.cpp 的 vr_publish_tracking 來這裡寫姿態。captureSource = 1 不經過這個檔。
 */
#pragma once

#include <cstdint>

#include "src/vr/palvr_abi.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace vr::palvr {

  struct pose_in_t {
    uint32_t sample_id = 0;
    uint32_t space_epoch = 0;
    int64_t sample_ticks = 0;
    int64_t predicted_display_ticks = 0;
    float head_pos[3] = {};
    float head_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float lin_vel[3] = {};
    float ang_vel[3] = {};
    bool vel_valid = false;
  };

  struct layout_t {
    float fov_tan[2][4] = {};
    float ipd_m = 0.0f;
    float eye_to_head_x[2] = {};
    bool fov_valid = false;
    /// §PALVR-EYE-AUTO：client 要求的每眼串流尺寸（palvr 用來挑遊戲的桌面模式）。0＝不提供
    uint16_t render_eye_w = 0;
    uint16_t render_eye_h = 0;
  };

  struct adapter_luid_t {
    bool ok = false;
    uint32_t low = 0;
    int32_t high = 0;
  };

  /// handle 是 server 行程內的 NT handle 值，由 bridge 擁有。log 不要印它們。
  struct source_t {
    bool ready = false;
    uint64_t generation = 0;
    void *tex_nt[3] = {};
    void *shared_fence_nt = nullptr;
    void *consumed_fence_nt = nullptr;
    void *evt_frame = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t eye_w = 0;
    uint32_t eye_h = 0;
    uint32_t luid_low = 0;
    int32_t luid_high = 0;
  };

  enum class read_e {
    none,
    torn,
    invalid,
    ok,
  };

  enum class phase_e {
    down,  ///< 沒有連上的 palvr
    waiting,  ///< 已連線，還沒 READY，或第一筆畫面還沒來
    live,
    writer_stale,  ///< writer heartbeat 超過 1 秒：回到黑幀，先不拆管線
  };

  /// 可重複呼叫。條碼模式由 services 起動；直接提交場次由 RTSP／display init 起動。
  bool start();
  void stop();

  /// client 已連上，而且這一場是直接提交或開了條碼。false 時呼叫端只多一次分支。
  bool pose_wanted();
  void publish_pose(const pose_in_t &pose);

  void set_layout(const layout_t &layout);
  void arm_session();
  void clear_session();
  bool session_armed();
  /// §PALVR-VIEW-TOGGLE：兩手握把長按 → 計數加一，下一筆姿態起帶給 palvr（切換第三／第一人稱）。回傳新的計數
  uint32_t bump_view_toggle();

  /// 目前握手成功的 palvr 行程。0＝還沒連上或已經拆線。這個 PID 已經過 bridge 的身分檢查。
  /// 直接提交場次的動態向量與手把用它，不用 SteamVR 的 scene_pid。
  uint32_t client_pid();

  /// 握手成功當下記下的 PID 與行程建立時間（FILETIME）。drop 之後 pid 為 0。
  /// 收場要結束遊戲時用這組對 process handle，不要等場次結束才拿 PID 去 OpenProcess。
  struct client_process_t {
    uint32_t pid = 0;
    uint32_t creation_low = 0;
    uint32_t creation_high = 0;
  };
  client_process_t client_process();

  adapter_luid_t encoder_adapter();
  source_t source();
  phase_e phase();

  /// skipped：這次 write_index 比上一筆接受的畫面跳過幾張（不含這張）。
  /// expected_generation 非 0 時，若目前連線 generation 已不同就回 read_e::none（不跨 generation 讀取）。
  read_e read_latest(palvr_frame_desc_t &out, uint64_t &skipped, uint64_t expected_generation = 0);

  /// 最近約 2 秒有發布過這個 sample_id 才回 true。sample_id 0 一律 false。
  bool sample_recent(uint32_t sample_id);
  uint32_t latest_pose_sample_id();
  uint8_t published_layout_epoch();

  void note_consume(uint64_t fence, uint64_t frame_seq, uint64_t copied, uint64_t skipped, uint64_t timeouts, uint64_t invalid);

  /// 擷取執行緒整段 capture() 持有。條碼執行緒在這段期間不 Signal consumed_fence。
  void begin_capture_consumer();
  void end_capture_consumer();

  /// 擷取端發現 fence 裝置遺失時呼叫。bridge 執行緒送 BYE 並拆連線。reason 用 PALVR_BYE_*。
  void request_bye(uint32_t reason);

  /// 除錯鍵 > 0 才做事。從共享貼圖讀回條碼格子，跟這一幀會送出的 echo sample 比，每 N 張印一行。
  void barcode_from_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const palvr_frame_desc_t &desc);

  int barcode_period();

}  // namespace vr::palvr
