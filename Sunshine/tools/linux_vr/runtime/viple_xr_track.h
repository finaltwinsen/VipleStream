// §LINUX-VR 追蹤共享檔的版面（server ↔ libviple_openxr.so）。兩邊都只 include 這一份，不依賴其他標頭。
//
// 三個檔，都放在「擷取 socket 所在的目錄」（預設 $XDG_RUNTIME_DIR/viple-vr；測試 server 用 vr_linux_capture_socket
// 指到自己的目錄時跟著走），所以每個 server 實例各自一份、互不覆寫：
//   tracking  server 寫、runtime 讀（seqlock）：整筆 0x5506（頭與兩手的姿態、速度、按鍵、扳機、搖桿、電量）
//             ＋協商到的視角（每眼四個 tan，不對稱）與眼距
//   stamp     runtime 寫、server 讀（seqlock）：這一幀算圖用的頭部姿態（對擷取環的 tick）
//   haptic    runtime 寫、server 讀（單寫單讀的環）：震動，server 轉成 0x5508 HAPTIC 送給 client
//
// 時間一律是 CLOCK_MONOTONIC 的 ns：server 的 platf::vr_clock_ticks() 與 runtime 的 XrTime 是同一個時鐘。
#pragma once

#include <cstdint>

namespace viple_xr {

  inline constexpr uint32_t kTrackMagic = 0x314B5456u;   // 'VTK1'
  inline constexpr uint32_t kStampMagic2 = 0x32534F56u;  // 'VOS2'
  inline constexpr uint32_t kHapticMagic = 0x31504856u;  // 'VHP1'
  inline constexpr uint32_t kTrackVersion = 1;
  inline constexpr uint32_t kTrackMapBytes = 4096;
  inline constexpr uint32_t kHapticSlots = 64;

  // 與 VIPLE_VR_POSE／vripc_pose_t 逐欄相同（52 B）。姿態是 client 的 grip pose，參考空間＝STAGE（地板 y=0）。
  // 速度是 OpenXR 的定義：線速度與角速度都在參考空間的座標軸上（不是機體座標）。
  struct TrackPose {
    float pos[3];
    float rot[4];  // x, y, z, w
    float lin_vel[3];
    float ang_vel[3];
  };

  // 與 VIPLE_VR_CONTROLLER_INPUT／vripc_ctrl_input_t 逐欄相同（24 B）
  struct TrackInput {
    uint32_t buttons;  // VIPLE_VR_BTN_*
    uint32_t touches;
    uint32_t press_ctr;
    uint16_t trigger;  // 0–65535
    uint16_t grip;
    int16_t stick_x;  // -32767–32767
    int16_t stick_y;
    uint8_t battery;  // 0–100，255＝未知
    uint8_t flags;  // b0 active、b1 focused
    uint8_t profile;
    uint8_t reserved;
  };

  // 0x5506 flags 與按鍵位元（與 VipleVr.h 同值；runtime 不 include common-c）
  inline constexpr uint8_t kTrkHmd = 0x01, kTrkLeft = 0x02, kTrkRight = 0x04;
  inline constexpr uint8_t kCtrlActive = 0x01;
  inline constexpr uint32_t kBtnSystem = 0x0001, kBtnMenu = 0x0002, kBtnA = 0x0004, kBtnB = 0x0008, kBtnThumbstick = 0x0010,
                            kBtnTrigger = 0x0020, kBtnGrip = 0x0040, kBtnThumbrest = 0x0100;

  struct TrackShm {
    uint32_t magic;  // kTrackMagic
    uint32_t seq;  // seqlock：奇數＝寫到一半
    uint32_t version;
    uint32_t session_open;  // 1＝有 VR 場次在跑（編排器 ACTIVE）；0 時 runtime 當作沒有頭盔資料
    uint64_t writes;  // 寫了幾筆追蹤（診斷用）
    int64_t pose_time_ns;  // 這筆姿態是預測到哪個時刻的（server 時鐘）
    int64_t arrival_ns;  // server 收到的時刻；runtime 用它判斷資料是否過期
    uint32_t sample_id;
    uint32_t predict_ns;
    uint16_t space_epoch;
    uint8_t flags;  // kTrk*
    uint8_t pad0;
    uint32_t pad1;
    TrackPose pose[3];  // HMD、左、右
    TrackInput input[2];  // 左、右
    // ── 協商結果（場次開始時寫一次；cfg_gen 每寫一次加一，0＝還沒寫過）──
    uint32_t cfg_gen;
    uint32_t eye_width;  // client 要的每眼像素（runtime 目前只記錄，算圖尺寸仍照 runtime.conf）
    uint32_t eye_height;
    uint32_t hz;
    float fov_tan[2][4];  // [眼][left, right, up, down]，都是正值的 tan
    float ipd_m;
    // §VR-PLAYAREA-LINUX（2026-12-08）：頭盔的活動範圍（STAGE 的矩形），高 16 位元＝寬、低 16 位元＝深，單位公分；
    // 0＝client 沒給。原本是補齊用的空欄位（一直寫 0），大小與位置不變，舊的 runtime 不讀它
    uint32_t play_area_cm;
  };

  inline constexpr uint32_t kStampHist = 8;

  struct StampEntry {
    uint64_t tick;
    uint32_t sample_id;
    uint32_t pad;
    float pos[3];
    float rot[4];
  };

  struct StampShm {
    uint32_t magic;  // kStampMagic2
    uint32_t seq;
    uint32_t sample_id;
    uint32_t pad;
    uint64_t tick;
    float pos[3];
    float rot[4];
    // 最近 kStampHist 幀（第 tick % kStampHist 格）。hist_n 為 0＝寫的一方是沒有這一段的舊版，只能對最新那一筆
    uint32_t hist_n;
    uint32_t pad2;
    StampEntry hist[kStampHist];
  };

  struct HapticEvt {
    uint32_t device;  // 1 左、2 右
    uint32_t duration_us;  // 0＝停止
    float frequency_hz;  // 0＝由 client 決定
    float amplitude;  // 0–1
    int64_t time_ns;
  };

  struct HapticShm {
    uint32_t magic;  // kHapticMagic
    uint32_t pad;
    uint64_t head;  // 已寫入的總筆數（runtime 遞增）；第 n 筆在 evt[n % kHapticSlots]
    HapticEvt evt[kHapticSlots];
  };

  static_assert(sizeof(TrackPose) == 52 && sizeof(TrackInput) == 24, "與 0x5506 的版面一致");
  static_assert(sizeof(TrackShm) <= kTrackMapBytes && sizeof(HapticShm) <= kTrackMapBytes && sizeof(StampShm) <= kTrackMapBytes, "一頁放得下");

}  // namespace viple_xr
