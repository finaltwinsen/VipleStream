/**
 * @file src/platform/linux/nvenc_cuda.h
 * @brief Linux VR 的 CUDA＋NVENC HEVC 骨架。不繼承 nvenc_base，避免獨立測試被 Sunshine 的 Boost／video 拉進去。
 *
 * 參數組裝（assemble_hevc_params／assemble_pic_params）對齊 src/nvenc/nvenc_base.cpp 的 VR intra refresh：
 *   cnt 夾在 2..60，0 當成 8；period 為 0 時用 1<<20（不要傳 0 給驅動）；period 必須大於 cnt。
 *   同一幀又要 IDR 又要 intra refresh 時只送 IDR。frameIntervalP 維持 1，不能有 B frame。
 * GPU 路徑的 open() 會呼叫同一組組裝函式，再抄進 NV_ENC_CONFIG。
 *
 * P1 實際編碼只走「匯入的 optimal-tiled 影像 → PTX 轉 NV12 → HEVC」。
 * 來源跟編碼尺寸不同時，同一個 kernel 在轉 NV12 時把來源鋪滿編碼尺寸。
 * ARGB／ABGR／ABGR10 的 buffer format 組得出來，給單元測試鎖住；open() 會拒絕它們。
 * 這台沒有 nvcc，PTX 用 clang --cuda-device-only 產生。
 *
 * 跟 video.cpp 的交界（細節寫在 vr_linux_capture.h）：
 *   convert_slot() 同步完成之後，擷取端才能 CaptureServer::release()。
 *   然後 encode_copied() 編已經落地的 NV12。IDR／intra refresh 由 encode_run 決定，這裡只負責照做。
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// local includes
#include "src/nvenc/nvenc_cuda_tune.h"  // §VR-CUDA-TUNE：使用者的 NVENC 設定（只依賴標準函式庫）
#include "src/platform/linux/vr_os_handle.h"
// §LOGFIX-1212 建置解鎖：這個 include 原本放在 namespace platf::linux_vr 內，會把
// vr::compat 定義成 platf::linux_vr::vr::compat；#pragma once 之後讓 vr_compat_host.h
// 找不到全域的 thumb_t／consist_status_e。暫時移到 namespace 外（內容未改）。
#include "src/platform/linux/vr_mv_est_core.h"  // §VR-DUAL-MV：viple_mv_cell_t
#include "src/vr/vr_dual_consist.h"
#include "src/vr/vr_dual_tiles.h"  // §VR-SINGLE-TILES：eye_spans_t（只依賴標準函式庫與 VipleVr.h）

namespace platf::linux_vr {

  // 跟 NV_ENC_BUFFER_FORMAT 的數值一致。標頭不引入 nvEncodeAPI.h，測試與編碼器共用這些常數。
  inline constexpr uint32_t kBufferNv12 = 0x00000001u;
  inline constexpr uint32_t kBufferArgb = 0x01000000u;
  inline constexpr uint32_t kBufferArgb10 = 0x02000000u;
  inline constexpr uint32_t kBufferAbgr = 0x10000000u;
  inline constexpr uint32_t kBufferAbgr10 = 0x20000000u;

  inline constexpr uint32_t kGopInfinite = 0xffffffffu;
  inline constexpr uint32_t kIntraPeriodOff = 1u << 20;
  inline constexpr uint32_t kPicFlagForceIdr = 0x2u;
  inline constexpr uint32_t kPicFlagOutputSpsPps = 0x4u;
  inline constexpr uint32_t kRateControlCbr = 0x2u;

  // NV_ENC_PIC_TYPE。lock bitstream 回報的就是這組。
  inline constexpr uint32_t kPicTypeP = 0x0u;
  inline constexpr uint32_t kPicTypeI = 0x02u;
  inline constexpr uint32_t kPicTypeIdr = 0x03u;
  inline constexpr uint32_t kPicTypeIntraRefresh = 0x06u;

  enum class PixelInput {
    Nv12,
    Argb,
    Abgr,
    Abgr10,
    Argb10,
  };

  // §VR-WIN-AV1（2026-12-09）：輸出格式。Linux 一律 HEVC（VR 擷取不收 AV1，vr/vr_av1_policy.h）；
  // AV1 只有 Windows 的 runtime 路徑（異色瞳 M1）在編碼卡有 AV1 NVENC 時才會要求。
  enum class VideoCodec {
    Hevc,
    Av1,
  };

  struct EncoderRequest {
    int cuda_device = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 90;
    uint32_t bitrate_kbps = 0;
    bool vr_intra_refresh = true;
    uint32_t intra_refresh_cnt = 0;  // 0 → 8，再夾到 2..60
    uint32_t intra_refresh_period = 0;  // 0 → 關閉週期性（實際填 kIntraPeriodOff）
    PixelInput pixel = PixelInput::Nv12;
    bool source_bgr = false;  // vk_format 44，PTX 的 bgr 旗標
    // §VR-COLOR-RANGE：client 要求的範圍（encoderCscMode 的 bit 0，跟 Windows host 的 VR 同一個來源）。
    // true＝full（0..255）。PTX 沒有 _v2 入口時 open() 會退回 limited，params().full_range 是實際值。
    bool full_range = false;
    // §VR-RFI：參考緩衝的張數（0＝預設 5）。丟張後要作廢的範圍必須小於這個數字，才還留著丟張之前那張可以參考
    uint32_t max_ref_frames = 0;
    // §VR-WIN-AV1：預設 HEVC（Linux 永遠是這個值）
    VideoCodec codec = VideoCodec::Hevc;
    // §VR-FOVEA-QP：分塊時編碼影像最上面 periph_rows 列（全視野那一塊）QP 加 periph_qp_delta（0＝不分）。
    // 一卡一眼的每個編碼器也是上半全視野、下半注視點，列數和整張時一樣。影像不是分塊的版面時不可以給
    int periph_qp_delta = 0;
    int periph_rows = 0;
    // §VR-CUDA-TUNE：使用者的 NVENC 設定（preset、two-pass、AQ、VBV、split encode）。預設＝內建值（P1，其他照 preset、VBV 一張）
    ::nvenc::cuda_tune::tune_t tune;
  };

  // §VR-WIN-AV1：照 nvenc_base.cpp 的 §VR-AV1-CBR——AV1 的 CBR 實測比要求多送約 9%，VR 場次的 average 乘 1000/1090、
  // max 用要求值、VBV 用縮放後的兩張（§VR-AV1-IDR-QUALITY，2026-12-14 起；原本一張，src/nvenc/nvenc_vr_vbv.h）。HEVC 不縮
  inline constexpr uint32_t kAv1CbrNumer = 1000u;
  inline constexpr uint32_t kAv1CbrDenom = 1090u;

  inline uint32_t av1_cbr_average_bps(uint32_t requested_bps) {
    return static_cast<uint32_t>(static_cast<uint64_t>(requested_bps) * kAv1CbrNumer / kAv1CbrDenom);
  }

  // §VR-RFI：VR 場次的參考緩衝。7 張參考＋目前這張＝8，是 HEVC level 5.2 在每眼 2160x2160 時的上限
  // （畫面大小超過該 level 上限的一半時 MaxDpbSize＝8）；可以作廢最多 6 張，144 Hz 約 41 ms、90 Hz 約 66 ms
  inline constexpr uint32_t kVrRefFrames = 7u;

  // §VR-COLOR-RANGE：HEVC VUI 的色彩描述（H.273 代碼）。轉換只做 BT.709，三個都是 1。
  inline constexpr uint32_t kVuiBt709 = 1u;
  inline constexpr uint32_t kVuiVideoFormatUnspecified = 5u;

  struct HevcParams {
    bool ok = false;
    const char *error = nullptr;
    int cuda_device = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t average_bitrate_bps = 0;
    uint32_t max_bitrate_bps = 0;
    uint32_t vbv_buffer_size = 0;
    uint32_t vbv_initial_delay = 0;
    uint32_t gop_length = kGopInfinite;
    uint32_t frame_interval_p = 1;
    uint32_t idr_period = kGopInfinite;
    uint32_t intra_refresh_cnt = 0;
    uint32_t intra_refresh_period = 0;
    bool periodic_intra_refresh = false;
    bool enable_intra_refresh = false;
    bool single_slice_intra_refresh = false;
    bool output_recovery_point_sei = false;
    bool repeat_sps_pps = true;
    uint32_t chroma_format_idc = 1;
    uint32_t max_num_ref_frames = 5;
    uint32_t num_ref_l0 = 1;
    bool ref_pic_invalidation = false;  ///< §VR-RFI：open() 之後填，驅動支援 nvEncInvalidateRefFrames
    uint32_t buffer_format = kBufferNv12;
    uint32_t rate_control_mode = kRateControlCbr;
    bool enable_ptd = true;
    // §VR-COLOR-RANGE：寫進 SPS VUI 的 video_signal_type（以前沒寫＝video_signal_type_present_flag 0，
    // 頭盔 client 會把沒標示的當 full，limited 的畫面就變成黑色發灰）。full_range 要跟 PTX 實際輸出一致。
    bool video_signal_type_present = true;
    uint32_t video_format = kVuiVideoFormatUnspecified;
    bool full_range = false;
    bool colour_description_present = true;
    uint32_t colour_primaries = kVuiBt709;
    uint32_t transfer_characteristics = kVuiBt709;
    uint32_t colour_matrix = kVuiBt709;
    // §VR-WIN-AV1：輸出格式。AV1 時上面的 VUI 欄位寫進 sequence header 的色彩描述，single_slice_intra_refresh 一律 false
    // （AV1 沒有這個欄位）。丟幀後用不用 ref_pic_invalidation 由協商決定（§VR-AV1-RFI，預設仍是 IDR）
    VideoCodec codec = VideoCodec::Hevc;
    // §VR-FOVEA-QP：同 EncoderRequest。open() 之後 periph_qp_delta＝0 代表沒有用差分圖（沒要求，或驅動不收）
    int periph_qp_delta = 0;
    int periph_rows = 0;
    // §VR-CUDA-TUNE：現在用的設定（中途退過就是退過的）。AV1 的 VBV 固定兩張，不看 tune.vbv_increase_pct
    ::nvenc::cuda_tune::tune_t tune;
  };

  struct PicParams {
    bool ok = false;
    const char *error = nullptr;
    uint32_t encode_pic_flags = 0;
    uint32_t force_intra_refresh_with_frame_cnt = 0;
    bool force_idr = false;
  };

  // 不碰 GPU。open() 用同一份結果填 NVENC。
  HevcParams assemble_hevc_params(const EncoderRequest &request);
  PicParams assemble_pic_params(const HevcParams &session, bool force_idr, uint32_t force_intra_refresh_frames);

  // §REVIEW-1204 U002#2：nvEncGetSequenceParams 讀回的 VPS／SPS／PPS（Annex-B）裡 HEVC SPS 的 tier 與 level。
  struct HevcLevelTier {
    bool ok = false;
    uint32_t level_idc = 0;  // general_level_idc，數值與 NV_ENC_LEVEL_HEVC_*（例如 5.1＝153）相同
    bool high_tier = false;  // general_tier_flag
  };

  // 不碰 GPU（給單元測試）。找不到 SPS、或去掉 emulation prevention 後不到 13 bytes 時 ok=false。
  HevcLevelTier parse_hevc_sps_level_tier(const uint8_t *data, size_t size);

  struct ConvertResult {
    bool ok = false;
    double convert_ms = 0;
    // §VR-COMPAT 黑畫面檢查：這一張剛轉好的 NV12 Y 平面的稀疏平均與最大亮度（0–255）。
    // 約每秒才取一次（其餘幀與取樣失敗都是 -1）；由 convert 這一側在同步完成後取，不碰編碼路徑。
    int luma = -1;
    int luma_max = -1;
    bool luma_full_range = false;
    // §VR-DUAL-CONSIST：同一幀兩眼一起取樣用的序號。由 display 的雙眼轉換迴圈每 2 秒發一次，兩眼帶同一個值；
    // 0＝這一幀不取樣（單眼路徑與 encode_slot 都不取）。has_thumb 時 thumb_seq 就是那個序號，兩眼相等才算一對。
    bool has_thumb = false;
    uint64_t thumb_seq = 0;
    double thumb_ms = 0;
    vr::compat::thumb_t thumb {};
    std::string error;
  };

  struct EncodedFrame {
    bool ok = false;
    std::vector<uint8_t> bitstream;
    uint32_t picture_type = 0;
    int avg_qp = -1;  // §VR-LINUX-QP：NVENC 回報的這一幀平均 QP（frameAvgQP）；-1＝沒有
    int gate_qp = -1;  // §VR-FOVEA-QP：給碼率控制器的平均 QP＝avg_qp 扣掉差分圖的平均（沒有差分圖時相同）
    double process_ms = 0;
    std::string error;
  };

  // §VR-SINGLE-MV：motion_*() 估的是編碼影像的哪一部分。Whole＝這個編碼器只編一隻眼（雙顯卡）；
  // LeftEye／RightEye＝一個編碼器編兩眼（並排，或 set_packed_tiles() 的上排），兩個各自 enable／launch／finish
  enum class MotionView {
    Whole,
    LeftEye,
    RightEye,
  };

  // §VR-DUAL-MV：這一隻眼的位移格子（cells 指向釘住的 host 緩衝，下一次 motion_launch() 之前有效）
  struct MotionResult {
    bool ok = false;
    bool timeout = false;  ///< 等到期限 GPU 還沒做完，這一張放棄
    const viple_mv_cell_t *cells = nullptr;  ///< 沒有跟上一張比（compare＝false）時是 nullptr
    int grid_w = 0;
    int grid_h = 0;
    double gpu_ms = -1;  ///< 這張卡上從第一個 kernel 開始到結果複製完（含被別的工作插隊的時間）；-1＝量不到
    double wait_ms = 0;  ///< 這次呼叫等了多久
  };

  class NvencCuda {
  public:
    NvencCuda();
    ~NvencCuda();

    NvencCuda(const NvencCuda &) = delete;
    NvencCuda &operator=(const NvencCuda &) = delete;

    // 用 device UUID 找 CUDA ordinal。對不到回 -1。name 可為 nullptr。不會建立 context。
    static int find_device_by_uuid(const uint8_t uuid[16], char *name, size_t name_len, std::string *error);

    // pixel 不是 Nv12 直接失敗，不會去動 GPU。ptx_path 是 bgra_to_nv12 的 PTX。
    // request.codec＝Av1 而這張卡的 NVENC 沒有 AV1 時失敗（last_error 寫明）。
    bool open(const EncoderRequest &request, const std::string &ptx_path);

    // §VR-ENC-OFFLOAD：只在強卡匯入擷取環把來源轉成 NV12，不開 NVENC session（強卡的轉換器）。
    // 之後可用 promote_to_encoder() 在同一個 context、同一塊 NV12 上接上 NVENC（退回強卡編碼時用，不搬目前那張）。
    bool open_convert_only(const EncoderRequest &request, const std::string &ptx_path);
    bool promote_to_encoder(const EncoderRequest &request);
    bool is_convert_open() const;
    bool convert_only() const;
    size_t nv12_pitch() const;

    // §VR-ENC-OFFLOAD：兩張卡都讀得到的 page-locked 中繼（cuMemHostAlloc 帶 PORTABLE）。
    // 呼叫時用這個物件的 context（必須已開）；free 也要在 context 開著時呼叫。
    bool alloc_portable_host(size_t bytes, void **out, std::string *error);
    void free_portable_host(void *ptr);

    // §VR-ENC-OFFLOAD：把一塊 NV12 用 cuMemcpy2DAsync 搬到釘住的 host 中繼，同步完才回。
    // back＝剛轉好、還沒換到前面的那塊（要 double_nv12()），否則是前面那塊。
    // 存取的列是 width bytes × rows 列（rows＝height×3/2，Y 與 UV 平面連續），pitch 用 dst_pitch。
    bool offload_read_to_host(bool back, void *dst_host, size_t dst_pitch, uint32_t width, uint32_t rows, double *ms, std::string *error);
    // 從 host 中繼用 cuMemcpy2DAsync 寫進一塊 NV12，同步完才回（第二張卡的編碼器用）。
    // back＝true 時可以跟 encode_copied() 同時跑：它讀前面那塊，這裡寫後面那塊，走各自的 stream。
    bool offload_write_from_host(bool back, const void *src_host, size_t src_pitch, uint32_t width, uint32_t rows, double *ms, std::string *error);

    // 已載入的 CUDA 裝置數。失敗回 0。不會建立 context。
    static int device_count();

    // §XID-ATTRIB：用 CUDA 的 cuDeviceGetPCIBusId 取得裝置的 PCI 位址（成功時 out 形如 "0000:01:00.0"）。不會建立 context。
    static bool device_pci_bus_id(int device, char *out, size_t len);

    // §VR-WIN-AV1：這個 CUDA 裝置的 NVENC 能不能出 AV1（開一個暫時的 context＋NVENC session 查 encode GUID 清單）。
    // 1＝能、0＝不能、-1＝查不到（*why 放原因）。結果依裝置編號快取（同一個行程裡編號不變）。會建立並銷毀 context。
    static int av1_support(int cuda_device, std::string *why);

    // 單邊上限。超過就不要匯入（改送等待畫面）。runtime 每眼最大 8192，並排最寬 16384。
    static inline constexpr uint32_t kMaxCaptureEdge = 16384u;

#if defined(_WIN32)
    // §VR-WIN-RUNTIME：用 adapter LUID（DXGI_ADAPTER_DESC::AdapterLuid）找 CUDA ordinal。對不到回 -1。不會建立 context。
    static int find_device_by_luid(uint32_t luid_low, int32_t luid_high, std::string *error);
#endif

    // 三個 opaque fd 一律吃掉（CUDA 匯入或 close），並把 fds[i] 設成 -1。
    // Windows（§VR-WIN-RUNTIME）：三個是 OPAQUE_WIN32 的 NT handle；CUDA 匯入不接手 handle 的所有權（跟 fd 不同），
    // 匯入成功或失敗都在這裡 CloseHandle，呼叫端一樣不必再關。
    // src_width、src_height 是 Vulkan 影像的像素。0 代表跟 open() 的編碼尺寸相同。
    // 不同時，convert_slot() 轉 NV12 的同時把來源鋪滿編碼尺寸（雙線性，不留邊）。
    bool import_ring(os_handle_t fds[3], const uint64_t sizes[3], uint32_t src_width = 0, uint32_t src_height = 0);

    // §VR-DUAL-EYE：放掉已匯入的環（擷取端離開之後不再佔著它的顯示記憶體）。沒有匯入時什麼都不做。
    void release_ring();

    // 環到達之後才知道 vk_format。44 是 BGRA。
    void set_source_bgr(bool bgr);

    // §VR-DUAL-EYE：只取來源影像橫向的一段 [x, x+w)，例如一張並排影像的其中一隻眼；高度仍是整張。
    // 要在 import_ring() 成功之後呼叫（import_ring 會把範圍清回整張）。w=0 取消。
    // 範圍超出來源、或 PTX 沒有 bgra_to_nv12_rect（舊的 PTX）時回 false，維持整張。
    bool set_source_rect(uint32_t x, uint32_t w);

    // 已匯入的來源（有設範圍時是那一段）跟編碼尺寸不同。
    bool scaling() const;

    // §VR-DUAL-TILES：一卡一眼＋注視點分塊。編碼尺寸必須是 tile_w × (2·tile_h)：上半＝整個來源縮小（全視野），
    // 下半＝注視點那塊（render_w×render_h 算圖座標裡 tile_w×tile_h 的裁切；來源實際尺寸不同時照比例換算）。
    // open() 之後呼叫，import_ring／release_ring 不會清掉；tile_w=0 取消。舊 PTX 沒有 bgra_to_nv12_tile_v2 時回 false。
    bool set_tiles(uint32_t tile_w, uint32_t tile_h, uint32_t render_w, uint32_t render_h);
    bool tiles() const;

    struct TileCrop {
      int x = 0;  ///< 注視點那塊在來源（這隻眼）裡的範圍
      int y = 0;
      int w = 0;
      int h = 0;
      int src_w = 0;  ///< 來源（這隻眼）的實際大小
      int src_h = 0;
    };

    // 分塊時的 convert_slot：org＝注視點那塊的左上角（算圖座標）。沒設分塊時等同 convert_slot。
    // consist_seq 非 0 時，這一張轉完順便抓兩眼一致性縮圖（同一個序號兩眼都要取）。
    ConvertResult convert_slot_tiles(int slot, int org_x, int org_y, TileCrop *crop_out = nullptr, uint64_t consist_seq = 0);

    // §VR-SINGLE-TILES（2026-12-17）：單卡一個編碼器編整張分塊。編碼尺寸必須是 (2·tile_w)×(2·tile_h)、tile_w 與 tile_h 都是偶數：
    // 上排左右眼的全視野、下排左右眼的注視點（四塊照 vr/vr_dual_tiles.h 的 packed_blits）。open() 之後呼叫，import_ring／
    // release_ring 不會清掉；tile_w=0 取消。舊 PTX 沒有 bgra_to_nv12_tile_v2 時回 false。
    // 跟 set_tiles()（一卡一眼，每個編碼器只編一隻眼）二選一，後設的那個生效。
    bool set_packed_tiles(uint32_t tile_w, uint32_t tile_h, uint32_t render_w, uint32_t render_h);

    // 設了 set_packed_tiles() 之後的 convert_slot：一次把兩眼的四塊都轉進同一張 NV12 並同步。
    // spans＝兩眼在來源影像裡的範圍（每次帶，因為換擷取環時會變）；org＝兩眼注視點那塊的左上角（算圖座標）。
    ConvertResult convert_slot_packed_tiles(int slot, const ::vr::dual_tiles::eye_spans_t &spans, const int org[2][2], TileCrop crop_out[2] = nullptr);

    // §VR-DUAL-PIPE（2026-12-09）：多一塊 NV12（各自向 NVENC 註冊），讓「轉下一張」跟「編這一張」可以同時進行。
    // 開啟之後：convert_slot*() 寫後面那塊，encode_copied()／fill_nv12() 用前面那塊，swap_nv12() 交換兩塊。
    // 沒開（預設）時兩者是同一塊、swap_nv12() 什麼都不做，行為跟以前一樣。
    // open() 之後、沒有編碼在進行時呼叫；close()／重新 open() 會收掉。失敗回 false（維持單塊，可照常使用）。
    bool enable_double_nv12();
    bool double_nv12() const;

    // §VR-DUAL-PIPE：剛轉好的那塊換到前面（下一次 encode_copied() 編它）。不可以跟 encode_copied()／fill_nv12() 同時呼叫。
    void swap_nv12();

    // 把 NV12（前面那塊）清成黑（照 params().full_range 選 0 或 16），沒有相符的 slot 時用來出畫面（phase 不再使用，2026-12-07 拿掉亮條）。
    bool fill_nv12(uint64_t phase);

    // 把 slot 轉成 NV12（有兩塊時寫後面那塊）並同步。成功之後呼叫端才可以 release 這個 slot。
    // §VR-DUAL-PIPE：有兩塊時可以跟另一條執行緒上的 encode_copied() 同時跑（兩者碰的是不同塊）。
    // §VR-DUAL-CONSIST：consist_seq 非 0 時順便抓 64×64 縮圖；同一個序號只取一次、兩眼由呼叫端帶同一個值。
    ConvertResult convert_slot(int slot, uint64_t consist_seq = 0);

    // 編已經在 NV12（前面那塊）裡的那張。process_ms 只含編碼。
    // §VR-DUAL-MV：after_submit 在影像已經交給 NVENC、還沒開始等結果時呼叫一次（這張交不出去就不呼叫），放進去的
    // 工作和硬體編碼重疊；不可以在裡面等 GPU。
    EncodedFrame encode_copied(uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames, const std::function<void()> &after_submit = {});

    // §VR-DUAL-MV（2026-12-20）：在這張卡上估這一隻眼的位移（vr_mv_est_core.h），讀前面那塊 NV12 的 Y。
    // 自己一條 CUDA stream，不跟轉換與編碼排隊（LeftEye 與 RightEye 共用一條：照順序做，兩段 gpu_ms 不重疊）。分塊時只看上半的全視野。cx、cy、tan_w、tan_h 是這隻眼的視野
    // （viple_mv_params_t）；max_grid_w／h＝兩眼合併後的格數上限。open()（分塊時還有 set_tiles()）之後呼叫；close() 會收掉。
    // PTX 沒有這些 entry、CUDA 少了需要的符號、配置失敗時回 false（原因在 last_error()），編碼不受影響。
    bool enable_motion(float cx, float cy, float tan_w, float tan_h, int max_grid_w, int max_grid_h, MotionView view = MotionView::Whole);
    bool motion_enabled(MotionView view = MotionView::Whole) const;

    // 把這一張排進 GPU、立刻回來。compare＝false：只留下這張的亮度當下一張的參考，輸出全 0。wvec＝2·(q_prev⁻¹·q_cur).xyz。
    // 成功之後一定要呼叫 motion_finish()，而且在那之前不可以 swap_nv12()／fill_nv12()／close()。失敗回 false（這一張沒有排進去）。
    // motion_finish 最多等 max_wait_ms；到期就放棄這一張（timeout），GPU 把它做完之前 motion_launch 一律回 false（motion_stale()）。
    // 放棄的那一趟可能還在讀已經換走的 NV12：讀到一半新畫面也沒關係，那份結果不會被用到。
    // move＝這隻眼從上一張到這一張移動了多少（公尺，上一張的頭部座標；全 0＝不知道，見 §VR-MV-PARALLAX）
    bool motion_launch(bool compare, const float wvec[3], const float move[3], MotionView view = MotionView::Whole);
    MotionResult motion_finish(double max_wait_ms, MotionView view = MotionView::Whole);
    bool motion_stale(MotionView view = MotionView::Whole) const;
    // 上一張的亮度在不在。編碼器重開（換卡）之後要先留下一張才有；這時 motion_launch 不可以帶 compare＝true
    bool motion_has_reference(MotionView view = MotionView::Whole) const;

    // convert 加 encode，不送 ack。process_ms 是兩段加總。slot 在整段結束前都不能還。
    EncodedFrame encode_slot(int slot, uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames);

    // §REVIEW-1204 U002#2：場次中途改碼率（nvEncReconfigureEncoder，resetEncoder=0：不清碼率控制與內部狀態；
    // forceIDR=0：不插 IDR；intra refresh 的設定照建立時，跟 Windows VR 的平滑過渡同一種做法）。
    // CBR 的 average＝max＝kbps×1000、VBV＝建立時幀率的一張（加上設定的 nvenc_vbv_increase；AV1 是縮放後的兩張），跟 assemble_hevc_params 同一條式子。
    // level／tier 用 open() 時讀回 SPS 固定住的值（參數集不變）。
    // 驅動接受才回 true 並更新 params()；失敗時印 [VIPLE-VR-LINUX] 並回 false，編碼器維持原本的碼率。
    // 要跟 encode_copied() 在同一條執行緒（encode_run）呼叫。
    bool reconfigure_bitrate(uint32_t bitrate_kbps);

    // §VR-CUDA-TUNE：現在在第幾級（0＝使用者要的，越大越快）、最後一級是第幾級（nvenc_cuda_tune.h 的 ladder）。
    // 兩者相同＝沒有更快的可以退（設定檔沒寫過時一直是 0／0；開的時候驅動不收使用者設定、改用內建值時是 最後／最後）。
    int tune_level() const;
    int tune_last_level() const;

    // 換到更快的那一級（level 要比現在大），驅動不收就再試更後面的。走 nvEncReconfigureEncoder（resetEncoder＝1、forceIDR＝1）：
    // preset、two-pass、AQ 會改變位元流用到的工具，參數集可能跟著變，所以下一張一定要是 IDR——呼叫端兩眼要一起帶 force_idr
    // （client 的硬體解碼器遇到參數集不同的 IDR 會重建，§SF-PARAMSETS；跟編碼器搬卡時相同）。碼率與釘住的 level／tier 不變。
    // 全部不收時回 false、編碼器維持原樣繼續編（之後 tune_last_level()＝現在這一級，不再試），並記下來讓下次開編碼器直接用
    // 退過的設定。不可以跟 encode_copied() 同時呼叫。
    bool relax_tune(int level);

    // §VR-RFI（2026-12-08）：丟張後改參考舊畫面。first_frame＝最早丟的那張的幀號（跟 encode 的 frame_index 同一套）。
    // can_invalidate_from 只算得不得行（不碰驅動）：驅動支援、編過至少一張、first_frame 在最後一張 IDR 之後、
    // 要作廢的 first_frame..最後編好的那張 比參考緩衝少（丟張之前那張還在）。
    // invalidate_from 真的作廢，呼叫時不可以有編碼在進行；失敗回 false（呼叫端這一張改 IDR）。
    bool can_invalidate_from(uint64_t first_frame) const;
    bool invalidate_from(uint64_t first_frame);

    void close();

    bool is_open() const;
    const HevcParams &params() const;
    std::string last_error() const;
    int cuda_device() const;

  private:
    struct Impl;
    Impl *impl_;
    bool open_impl(const EncoderRequest &request, const std::string &ptx_path, bool convert_only);
    bool init_nvenc(const EncoderRequest &request, bool preserve_front);
  };

}  // namespace platf::linux_vr
