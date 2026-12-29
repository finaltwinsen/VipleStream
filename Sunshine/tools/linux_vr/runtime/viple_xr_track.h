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

#include <cstddef>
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

  // §VR-RT-PACE（2026-12-20）：server 給 runtime 虛擬 vsync 的指令（規則與新舊混搭在 viple_xr_pace.h）。
  // 接在 TrackShm 最後面、版號不變：舊的 runtime 不讀它
  struct PaceCmd {
    uint32_t epoch;  // 這一場的編號（每場重抽，不為 0）。0＝沒有指令（舊 server）
    uint32_t hz_gen;  // 每要求一次更新率就加一
    uint32_t hz_mhz;  // 要求的更新率（mHz）；0＝照協商的值
    int32_t base_ppm;  // 週期修正（正＝變長），±350
    int32_t burst_ppm;  // burst_until_ns 之前改用這個值，±5000
    uint32_t stride;  // §VR-HALF-STRIDE：每幾格放行一次 xrWaitFrame。0/1＝每格照舊（舊 server 在這裡寫 0）、2＝每兩格一次（半速場次讓遊戲照送出的節拍跑）。大小與位移不變：舊 runtime 不讀它、新 runtime 讀到 0 就照舊
    int64_t burst_until_ns;
    uint64_t writes;  // 寫這一筆時的 TrackShm::writes。對不上＝之後是不認得這一段的舊 server 在寫，這裡是殘值
  };

  // §VR-HEAD-SMOOTH（2026-12-26）：頭部位置外插用的加速度與開關（規則在 viple_xr_head.h）。接在 TrackShm 最後面、版號不變：
  // 舊的 runtime 不讀它；舊的 server 不寫它（writes 對不上），runtime 就照原本的等速外插
  struct HeadAcc {
    float lin[3];  // 頭部的線加速度（STAGE 座標軸，m/s²），已經平滑並限幅；估不出來時是 0
    float gain;  // 二次項的比例（0–1）；0＝不用加速度
    uint32_t flags;  // kHeadSmooth
    uint32_t pad;
    uint64_t writes;  // 寫這一筆時的 TrackShm::writes。對不上＝殘值，整段不採用
  };
  inline constexpr uint32_t kHeadSmooth = 1u;  // 頭部位置／轉動放寬上限並接軌平滑；沒有這個位元＝照舊

  // §VR-HEAD-SMOOTH 第二輪（2026-12-27）：頭部轉動外插用的角加速度（世界座標軸，rad/s²）。接在 TrackShm 最尾端、
  // 版號不變：舊的 runtime 不讀它；舊的 server 不寫它（writes 對不上），runtime 就照舊只做等角速度外插
  struct HeadAngAcc {
    float ang[3];  // 頭部的角加速度（世界座標軸，rad/s²），已經平滑並限幅；估不出來時是 0
    uint32_t flags;  // kHeadSmooth
    uint64_t writes;  // 寫這一筆時的 TrackShm::writes。對不上＝殘值，整段不採用
  };

  // §ASYM-VRS-GAZE（2026-12-30）：頭盔回報的視線，給弱卡那隻眼的清晰區跟著視線走。
  // 接在 TrackShm 最尾端、版號不變：舊 runtime 不讀它；舊 server 不寫它（writes 對不上）＝當作沒有資料退回中央。
  // tx／ty 是 tan（tx 向右為正、ty 向上為正，和 display 的 gaze_origin 同一種方向），每眼各一組。
  struct TrackGaze {
    float tx[2];  // [眼 0 左、1 右] 向右為正的 tan
    float ty[2];  // [眼] 向上為正的 tan
    uint32_t flags;  // kGazeValid：整筆有效（閉眼、信心 0、樣本太舊、非有限值時為 0）
    uint32_t pad;
    int64_t arrival_ns;  // server 收到的時刻（runtime 時鐘）；0＝還沒有
    uint64_t writes;  // 寫這一筆時的 TrackShm::writes。對不上＝殘值，不採用
  };
  inline constexpr uint32_t kGazeValid = 1u;

  // runtime 的回報（接在 StampShm 最後面：Windows 的 tracking 區對 runtime 是唯讀的）。自己的 seqlock，不和戳記共用
  struct PaceAck {
    uint32_t seq;
    uint32_t epoch;  // 照抄 PaceCmd::epoch。舊的 runtime 不寫；別場留下的對不上
    uint32_t hz_gen;  // 已經套用的 PaceCmd::hz_gen
    uint32_t hz_mhz;  // 已經套用的 PaceCmd::hz_mhz
    int32_t ppm;  // 最近一格用的修正（診斷）
    uint32_t pad;
    int64_t seen_ns;  // 最近一次 xrWaitFrame
  };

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
    PaceCmd pace;  // §VR-RT-PACE（2026-12-20）
    HeadAcc head_acc;  // §VR-HEAD-SMOOTH（2026-12-26）
    HeadAngAcc head_ang_acc;  // §VR-HEAD-SMOOTH 第二輪（2026-12-27）
    TrackGaze gaze;  // §ASYM-VRS-GAZE（2026-12-30）
  };

  inline constexpr uint32_t kStampHist = 8;

  struct StampEntry {
    uint64_t tick;
    uint32_t sample_id;
    uint32_t late_code;  // §VR-LATCH-ONTIME：viple_xr_pace.h 的 pace_late_code()。原本是補齊用的空欄位，舊的 runtime 一直寫 0＝不知道
    float pos[3];
    float rot[4];
  };

  struct StampShm {
    uint32_t magic;  // kStampMagic2
    uint32_t seq;
    uint32_t sample_id;
    uint32_t late_code;  // 同 StampEntry::late_code
    uint64_t tick;
    float pos[3];
    float rot[4];
    // 最近 kStampHist 幀（第 tick % kStampHist 格）。hist_n 為 0＝寫的一方是沒有這一段的舊版，只能對最新那一筆
    uint32_t hist_n;
    uint32_t pad2;
    StampEntry hist[kStampHist];
    PaceAck pace;  // §VR-RT-PACE（2026-12-20）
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
  // 尾端加的欄位不可以動到前面：舊的 runtime 與 server 照這兩個位移之前的版面讀寫
  static_assert(offsetof(TrackShm, pace) == 320 && offsetof(StampShm, pace) == 448, "舊版面不變");
  static_assert(sizeof(HeadAcc) == 32 && offsetof(TrackShm, head_acc) == 360, "接在 PaceCmd 之後，前面的位移不變");
  static_assert(sizeof(HeadAngAcc) == 24 && offsetof(TrackShm, head_ang_acc) == 392, "接在 HeadAcc 之後，前面的位移不變");
  static_assert(sizeof(TrackGaze) == 40 && offsetof(TrackShm, gaze) == 416, "接在 HeadAngAcc 之後，前面的位移不變");

}  // namespace viple_xr
