/**
 * @file src/platform/linux/vr_linux_capture.h
 * @brief Linux VR 擷取環的 server 端（聽 capture.sock、收 fd、管 slot／ack）。
 *
 * 線上格式對齊 Sunshine/tools/linux_vr/runtime/viple_xr_proto.h（magic 0x56585231，'VXR1'）：
 *   AF_UNIX SOCK_SEQPACKET，$XDG_RUNTIME_DIR/viple-vr/capture.sock
 *   接收端 listen，runtime／present layer connect。
 *   InitMsg 一次帶 kSlots 個 OPAQUE_FD（SCM_RIGHTS）；之後每幀一則 FrameMsg；
 *   我們讀完那個 slot 才回 AckMsg，對方才會再寫同一個 slot。三個 slot 都沒還，對方丟幀、不卡遊戲。
 *
 * 向後相容：InitMsg 的大小與欄位順序不變。reserved == 0（既有 OpenXR runtime）一律當成
 * 「OpenXR runtime、左右並排」。要標來源必須把 version（低 8 bit）設成 >= 1，見 pack_reserved()。
 * 這樣 present layer 的 SBS 與 runtime 的「兩眼分開」可以走同一條 socket，用欄位區分，舊的 runtime 不用改。
 *
 * ── 之後怎麼接 SS/video.cpp（這次 P1 不改 video.cpp，也不進 Sunshine/CMakeLists.txt）──
 *
 * Windows 的參考是 platf::dxgi::display_vr_t::capture()（src/platform/windows/display_vr.cpp）：
 *   1. pull_free_image_cb 從影像池拿一張 platf::img_t。
 *   2. 等 driver 的 fence（CPU 端，display_vr.cpp 約 1048–1088 行）確認 GPU 寫完，才 CopyResource。
 *   3. 把 frame id、present 時刻、echo 填進 img_t::vr（video::vr_frame_meta_t）。
 *   4. push_captured_image_cb(img, true) 交給 captureThread。
 *   5. video.cpp 的 encode_run 從這條佇列取圖，自己決定 force IDR（300 ms 冷卻）、
 *      mail::vr_refresh → forceIntraRefreshWithFrameCnt、ABR、除頻、100 ms 重送。
 *      擷取端不自己決定這些。
 *
 * Linux 這條環的等價關係：
 *   - FrameMsg 是在對方 vkWaitForFences 之後才送的，所以送到時像素已經寫完。
 *     這版協定沒有 semaphore fd；規格書 §1.6 的 cuWaitExternalSemaphoresAsync 要等以後
 *     訊息真的帶 semaphore 再加。現在不能在收到 FrameMsg 之前去讀 slot。
 *   - AckMsg 對應 Windows 的 consumed fence：NV12 拷貝（或 encode device 的 convert）
 *     同步完成之後才能 release()。NVENC 讀的是另一塊 NV12，ack 之後對方可以覆寫 slot。
 *   - 三個 slot 就是在途上限。encode_run 比擷取慢時，對方自然丟幀，擷取端不要另外做一份無限佇列。
 *
 * 建議的接法（下一階段，仍走 encode_run，不在擷取端編碼）：
 *   platf::display() 在 VR 擷取來源建立一個 display，capture() 裡：
 *     wait_event() 看到 Ring：用 device_uuid 對 CUDA 裝置，nvenc_cuda 匯入 fd。
 *       寬高變了就回 capture_e::reinit，讓 video.cpp 拆掉重建 encoder（會有一張 IDR）。
 *     wait_event() 看到 Frame：pull 一張 img，把 tick 填進 vr.frame_id、
 *       display_time_ns 換算進 vr.present_qpc，source／layout／eye split 留在 img 的平台延伸。
 *       slot 保持 Held，不要在 capture() 裡 ack。
 *     encode device 的 convert() 做 PTX→NV12、同步，然後 CaptureServer::release(epoch, slot)。
 *     push_captured_image_cb 之後，IDR／intra refresh／碼率仍由 encode_run 的信箱決定，
 *     呼叫 nvenc_cuda::encode_slot(..., force_idr, force_intra_refresh_frames)。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace platf::linux_vr {

  inline constexpr uint32_t kProtoMagic = 0x56585231u;  // 'VXR1'
  inline constexpr int kSlots = 3;
  inline constexpr const char *kSocketDir = "viple-vr";
  inline constexpr const char *kSocketName = "capture.sock";

  // Vulkan 格式編號，跟 runtime 送出來的 vk_format 一致。
  inline constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37;
  inline constexpr uint32_t kVkFormatB8G8R8A8Unorm = 44;

  // 跟 viple_xr::InitMsg 欄位順序、對齊必須一致。改欄位就是斷線，不要加在中間。
  struct InitMsg {
    uint32_t magic;
    uint32_t epoch;
    uint32_t width;  // 整張圖的寬（SBS 時是左右合計）
    uint32_t height;
    uint32_t eye_width;  // SBS：左眼寬，右眼從這裡開始。0 表示對半切。
    uint32_t vk_format;
    uint32_t pid;
    uint32_t reserved;  // 見 pack_reserved()。0 = 既有 OpenXR runtime 的 SBS。
    uint64_t alloc_size[kSlots];
    uint8_t device_uuid[16];
  };

  struct FrameMsg {
    uint64_t tick;
    uint32_t epoch;
    uint32_t slot;
    int64_t t_submit_ns;
    int64_t t_ready_ns;
    int64_t display_time_ns;
  };

  struct AckMsg {
    uint32_t epoch;
    uint32_t slot;
  };

  static_assert(sizeof(InitMsg) == 72, "InitMsg 必須維持 72 bytes，才能接既有 runtime");
  static_assert(sizeof(FrameMsg) == 40, "FrameMsg 必須維持 40 bytes");
  static_assert(sizeof(AckMsg) == 8, "AckMsg 必須維持 8 bytes");
  static_assert(offsetof(InitMsg, alloc_size) == 32, "alloc_size 偏移變了，線上格式已不相容");
  static_assert(offsetof(InitMsg, device_uuid) == 56, "device_uuid 偏移變了，線上格式已不相容");

  // reserved 的切法（只有 version >= 1 才看後面的欄位）：
  //   [7:0]   version。0 = 舊 runtime，強制 OpenXR + SBS。
  //   [11:8]  source。0 OpenXR runtime，1 present layer。其他值當成 OpenXR，並標 source_recognized=false。
  //   [15:12] layout。0 一張 SBS，1 兩眼分開（這張圖是單眼）。其他值當成 SBS。
  //   [16]    layout 為兩眼分開時的眼別：0 左、1 右。
  //   [31:17] 保留，讀的時候忽略，以後才能再加。
  enum class CaptureSource : uint32_t {
    OpenxrRuntime = 0,
    PresentLayer = 1,
  };

  enum class CaptureLayout : uint32_t {
    Sbs = 0,
    SeparateEyes = 1,
  };

  inline constexpr uint32_t kReservedVersionMask = 0xffu;
  inline constexpr uint32_t kReservedSourceShift = 8;
  inline constexpr uint32_t kReservedLayoutShift = 12;
  inline constexpr uint32_t kReservedEyeBit = 1u << 16;

  inline uint32_t pack_reserved(uint32_t version, CaptureSource source, CaptureLayout layout, bool right_eye) {
    uint32_t packed = version & kReservedVersionMask;
    packed |= (static_cast<uint32_t>(source) & 0xfu) << kReservedSourceShift;
    packed |= (static_cast<uint32_t>(layout) & 0xfu) << kReservedLayoutShift;
    if (right_eye) {
      packed |= kReservedEyeBit;
    }
    return packed;
  }

  struct EyeSplit {
    uint32_t left_x = 0;
    uint32_t left_w = 0;
    uint32_t right_x = 0;
    uint32_t right_w = 0;
    bool stereo = false;  // 左右眼都在這張圖裡
    int single_eye = -1;  // 兩眼分開時 0 左、1 右；SBS 為 -1
  };

  inline EyeSplit make_eye_split(CaptureLayout layout, bool right_eye, uint32_t width, uint32_t eye_width) {
    EyeSplit split;
    if (layout == CaptureLayout::SeparateEyes) {
      split.single_eye = right_eye ? 1 : 0;
      split.stereo = false;
      if (right_eye) {
        split.right_x = 0;
        split.right_w = width;
      } else {
        split.left_x = 0;
        split.left_w = width;
      }
      return split;
    }
    uint32_t left = eye_width;
    if (left == 0 || left > width) {
      left = width / 2;
    }
    split.left_x = 0;
    split.left_w = left;
    split.right_x = left;
    split.right_w = width - left;
    split.stereo = split.left_w > 0 && split.right_w > 0;
    split.single_eye = -1;
    return split;
  }

  struct ParsedInit {
    bool ok = false;
    std::string error;
    InitMsg msg {};
    uint32_t version = 0;
    CaptureSource source = CaptureSource::OpenxrRuntime;
    CaptureLayout layout = CaptureLayout::Sbs;
    bool right_eye = false;
    bool source_recognized = true;
    bool layout_recognized = true;
    bool bgr = false;  // vk_format 是 B8G8R8A8
    EyeSplit split {};
  };

  struct ParsedFrame {
    bool ok = false;
    std::string error;
    FrameMsg msg {};
  };

  // n 可以比 sizeof(InitMsg) 大：多出來的尾巴忽略（以後加欄位用）。magic 不對或比 72 小則失敗。
  ParsedInit parse_init_message(const void *bytes, size_t size);
  // FrameMsg 目前必須剛好 40 bytes。沒有 magic，不能跟較長的 InitMsg 混在一起猜。
  ParsedFrame parse_frame_message(const void *bytes, size_t size);

  std::string default_capture_socket_path();

  // slot 狀態機，不含 socket。給單元測試直接打，server 也用同一份。
  // Held = 已交給上層、還沒 release。release 成功才變回空的，重複 release 失敗。
  class SlotBook {
  public:
    void reset(uint32_t epoch);
    uint32_t epoch() const;
    bool held(uint32_t slot) const;
    int held_count() const;

    // epoch 不符、slot 越界、或這個 slot 還 Held：拒絕，狀態不變。
    bool on_frame(uint32_t epoch, uint32_t slot);
    // 只有「這個 epoch、這個 slot 正 Held」才成功並清掉。重複呼叫失敗。
    bool release(uint32_t epoch, uint32_t slot);

  private:
    uint32_t epoch_ = 0;
    bool held_[kSlots] {};
  };

  class CaptureServer {
  public:
    struct Options {
      std::string socket_path;  // 空的就用 default_capture_socket_path()
    };

    enum class Kind {
      Ring,  // 新的擷取環。fds 由呼叫端負責：匯入或 close。
      Frame,
      Disconnected,
    };

    struct Event {
      Kind kind = Kind::Disconnected;
      ParsedInit ring;
      FrameMsg frame {};
      int fds[kSlots] = {-1, -1, -1};
    };

    struct Stats {
      uint64_t connects = 0;
      uint64_t disconnects = 0;
      uint64_t inits = 0;
      uint64_t frames = 0;
      uint64_t rejected_frames = 0;
      uint64_t acks = 0;
      uint64_t duplicate_releases = 0;
    };

    CaptureServer();
    ~CaptureServer();

    CaptureServer(const CaptureServer &) = delete;
    CaptureServer &operator=(const CaptureServer &) = delete;

    bool start(const Options &options);
    void stop();

    // 佇列空了就等到 timeout。stop 之後回 false。
    bool wait_event(Event &event, std::chrono::milliseconds timeout);

    // 送出一則 AckMsg。slot 不是 Held（已經 ack、epoch 錯、斷線）回 false，而且不送第二次。
    bool release(uint32_t epoch, uint32_t slot);

    Stats stats() const;
    const std::string &socket_path() const;
    std::string last_error() const;

  private:
    struct Impl;
    Impl *impl_;
  };

  void close_ring_fds(CaptureServer::Event &event);

}  // namespace platf::linux_vr
