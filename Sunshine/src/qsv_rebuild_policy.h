/**
 * @file src/qsv_rebuild_policy.h
 * @brief §QSV-ABR／§ABR-REBUILD／§QSV-INPLACE：FFmpeg 編碼器換碼率時直接改還是重建（純邏輯，方便單元測試）。
 *
 * FFmpeg 裡只有 *_nvenc、libx264 與 *_qsv 會在編碼中套用新的 bit_rate／rc_max_rate；*_amf、*_vaapi、*_mf、*_vulkan、
 * *_videotoolbox、libx265、libsvtav1 只在開編碼器時讀一次，之後改了不生效，只能用新碼率重建。
 *
 * 重建的代價（Intel UHD、2.1.27～2.1.41 的主機 log，137 次）：一張關鍵幀，畫面停住中位數 0.54 秒、p90 1.27 秒、最長 2.46 秒。
 * 所以重建要少：
 *   - 調降：同一個編碼器用滿 2 秒就重建（壅塞時要盡快降下來）。
 *   - 回升：待套用的碼率到目前的 2 倍才重建；不到 2 倍的，等這個編碼器用滿 10 秒再套用。
 *
 * §QSV-INPLACE（2026-12-23）：Quick Sync 的 H.264／HEVC 多半可以直接改，那一張只多編 3～5 毫秒（同一台機器重建要 230～320）。
 * 做不到的情況與失敗時怎麼走在下面的 in_place_t。以前一律重建，是因為當初踩到的是 VR 的 150 Mbps 往下調（會跨過下面說的倍數）。
 */
#pragma once

#include <algorithm>
#include <string_view>
#include <utility>

namespace video::qsv_rebuild {
  constexpr long kMinAgeMs = 2000;  ///< 同一個編碼器至少用這麼久才重建
  constexpr long kRampSettleMs = 10000;  ///< 回升幅度不到 kRampFactor 倍時，等這麼久再套用
  constexpr int kRampFactor = 2;

  /// §ABR-REBUILD：FFmpeg 編碼器改 avctx->bit_rate 後，不管改成多少都會在下一張生效。
  /// 只有 *_nvenc 與 libx264；其他（含未知編碼器）一律回 false，改走重建以免假裝生效。*_qsv 有條件，看 in_place_t。
  constexpr bool takes_bitrate_in_place(std::string_view codec_name) {
    return codec_name == "libx264" || codec_name.find("nvenc") != std::string_view::npos;
  }

  /// @param current_kbps 目前這個編碼器的碼率（建立時的，或直接改過之後的）
  /// @param pending_kbps 待套用的碼率（0＝沒有）
  /// @param age_ms 目前這個編碼器已經用了多久
  constexpr bool due(int current_kbps, int pending_kbps, long age_ms) {
    if (pending_kbps <= 0 || age_ms < kMinAgeMs) {
      return false;
    }
    if (pending_kbps < current_kbps) {
      return true;
    }
    if ((long long) pending_kbps >= (long long) current_kbps * kRampFactor) {
      return true;
    }
    return age_ms >= kRampSettleMs;
  }

  /// 這次的碼率變動要把編碼器重建成多少 kbps；0＝差不到一成，維持目前的編碼器（當作已套用）。
  /// 建立編碼器時碼率會被主機的 max_bitrate 夾過，所以目標也要先用同一把尺夾過再比：不夾的話，目標高過上限時
  /// 每次調整都算「差超過一成」，重建出碼率一模一樣的編碼器，白送一張關鍵幀。
  /// @param enc_kbps 這次要套用的編碼器設定值
  /// @param host_max_kbps 主機設定的碼率上限（0＝沒有）
  /// @param current_kbps 目前這個編碼器實際的碼率（已經夾過）
  constexpr int rebuild_target_kbps(int enc_kbps, int host_max_kbps, long long current_kbps) {
    const int want = host_max_kbps > 0 ? std::min(enc_kbps, host_max_kbps) : enc_kbps;
    const long long diff = want > current_kbps ? want - current_kbps : current_kbps - want;
    return diff * 10 < current_kbps ? 0 : want;
  }

  // ── §QSV-INPLACE：Quick Sync 在編碼中直接改碼率與幀率 ──

  constexpr int kInPlaceFailLimit = 2;  ///< 一場失敗這麼多次就不再直接改，之後都重建

  /// *_qsv 裡可以在編碼中改碼率與幀率的格式。AV1 沒有硬體驗過，維持重建
  constexpr bool qsv_changes_in_place(std::string_view codec_name) {
    return codec_name == "h264_qsv" || codec_name == "hevc_qsv";
  }

  /// Quick Sync 的碼率欄位只有 16 位元，FFmpeg（qsvenc.c 的 brc_param_multiplier）放不下時除以這個倍數。
  /// 倍數變了，編碼中重設會回 incompatible video parameters
  constexpr int rate_multiplier(int kbps) {
    return (kbps + 0x10000) / 0x10000;
  }

  /// 直接改碼率時要一起設的單張上限（位元組）：平均一張的 1.4 倍，跟 low_delay_brc 在開啟時自己定的一樣。
  /// 不設的話驅動留著開啟時的上限，調降之後 HEVC 平均超出目標 32%（實測；設了是 1%）
  constexpr int max_frame_bytes(int kbps, double fps) {
    return fps > 0 ? (int) (kbps * 1000.0 / 8 / fps * 1.4) : 0;
  }

  /**
   * @brief 「直接改」的條件與失敗時的走法。一場串流一份（跨編碼器重建），只給編碼執行緒用。
   *
   * 能直接改的條件：
   *   - 倍數跟開啟時相同。
   *   - 新碼率的 4 倍不超過「開啟時的碼率 × 幀率」。FFmpeg 的輸出緩衝在開啟時照當時的碼率決定大小（約 2 秒的份量），之後不會變大；
   *     一張放不下就編不出來。實測 60 fps 時開啟碼率的 33 倍都成功、40 倍有的失敗，30 fps 是 28／31 倍；這裡用幀率的四分之一（15、7.5 倍）。
   *     倍數是 1080p 一般畫面量的；4K 整張雜訊在這個界線內仍可能放不下，那時靠 on_failure() 重建。
   *
   * 失敗時（呼叫端照 on_failure() 的回傳值重建）：馬上重建，絕不再送任何東西給同一個編碼器，拆除前的沖洗也不要做。
   * 實測一張放不下而失敗之後，再送一張就不會返回，整條編碼執行緒卡死；馬上關掉重建則正常。
   */
  class in_place_t {
  public:
    /// 新的編碼器開好了（每個編碼器都要叫，不是 Quick Sync 的也要）
    void on_open(std::string_view codec_name, int kbps) {
      usable_ = qsv_changes_in_place(codec_name) && failures_ < kInPlaceFailLimit;
      open_kbps_ = kbps_ = kbps;
      changed_ = false;
      settling_ = false;
      first_frame_ = true;
      rebuild_ = false;
    }

    /// 這個編碼器可以直接改（個別的值還要看 fits()）
    bool usable() const {
      return usable_;
    }

    /// 編碼器現在的碼率（直接改過之後的）
    int kbps() const {
      return kbps_;
    }

    bool fits(int kbps, double fps) const {
      return usable_ && kbps > 0 && fps > 0 && rate_multiplier(kbps) == rate_multiplier(open_kbps_) && kbps * 4.0 <= open_kbps_ * fps;
    }

    /// 已經把新的值寫進編碼器（下一張才真的送進驅動）
    void on_change(int kbps) {
      kbps_ = kbps;
      changed_ = true;
      settling_ = true;
    }

    /// 編出一張。@return true＝這是換碼率多出來的關鍵幀（HEVC 跨過 level 時驅動自己插一張，升降都會），要記進關鍵幀的計數
    /// @param own_key 這一張是關鍵幀，而且不是我們要的
    bool on_encoded(bool own_key) {
      const bool extra = settling_ && !first_frame_ && own_key;
      settling_ = false;
      first_frame_ = false;
      return extra;
    }

    /// 這個編碼器編不出來了。@return 要用多少 kbps 重建；0＝它沒有被直接改過，不是這裡造成的
    int on_failure() {
      if (!usable_ || !changed_) {
        return 0;
      }
      usable_ = false;
      ++failures_;
      rebuild_ = true;
      return kbps_;
    }

    /// 因為別的原因（改幀率、改解析度）要換編碼器時，下一個要用多少開；0＝照原本的。直接改到比開啟時高的才要：照原本的開，
    /// 直接改不回現在的值，會先糊兩秒再重建一次。比較低的不必，開好再直接降下來就好，之後往上爬的空間也比較大
    int reopen_kbps() const {
      return usable_ && kbps_ > open_kbps_ ? kbps_ : 0;
    }

    int failures() const {
      return failures_;
    }

    /// 外層迴圈問：剛剛那次離開是不是為了這個重建（是的話不必等就可以再開）。問過就清掉
    bool take_rebuild() {
      return std::exchange(rebuild_, false);
    }

  private:
    bool usable_ = false;
    int open_kbps_ = 0;  ///< 開啟時的碼率。要另外存：直接改之後 rc_max_rate 就不是它了
    int kbps_ = 0;
    int failures_ = 0;
    bool changed_ = false;  ///< 這個編碼器被直接改過
    bool settling_ = false;  ///< 改了還沒編出下一張
    bool first_frame_ = true;  ///< 這個編碼器還沒編過（第一張本來就是關鍵幀）
    bool rebuild_ = false;
  };

  /// 控制端（編碼器還沒開、拿不到實際的 codec 名稱時）用的同一個判斷：照選到的編碼器與影像格式猜「改碼率要不要重建」。
  /// 要跟上面對得上：軟體編碼的 H.264 是 libx264（就地改），HEVC 是 libx265、AV1 是 libsvtav1（要重建）；
  /// Quick Sync 的 H.264／HEVC 可以直接改，AV1 要重建。
  /// @param encoder_name video.cpp 的 encoder_t::name
  /// @param video_format 0＝H.264、1＝HEVC、2＝AV1
  constexpr bool encoder_rebuilds_for_bitrate(std::string_view encoder_name, int video_format) {
    if (encoder_name == "software") {
      return video_format == 1 || video_format == 2;
    }
    if (encoder_name == "quicksync") {
      return video_format != 0 && video_format != 1;
    }
    return encoder_name == "amdvce" || encoder_name == "mediafoundation" || encoder_name == "vaapi" || encoder_name == "vulkan" ||
           encoder_name == "videotoolbox";
  }

  /**
   * @brief §RELAY-WS-RATE：這一場從 start_kbps 起跑、之後可能爬到 ceiling_kbps 時，編碼器要用多少建立。
   *
   * 照上限建立、第一張之前再就地降到起跑值，之後往上爬就不必重建（NVENC 的 level、Quick Sync 的 level 與輸出緩衝都照建立時的
   * 碼率定）。Quick Sync 只能在同一個倍數內改，所以最多開到那個倍數的頂端。其他編碼器照起跑值建立：它們不一定能就地改，
   * 照上限建等於開場就用全速。
   */
  constexpr int open_kbps(std::string_view encoder_name, int video_format, int start_kbps, int ceiling_kbps) {
    if (start_kbps <= 0 || start_kbps >= ceiling_kbps || encoder_name == "nvenc") {
      return ceiling_kbps;
    }
    if (encoder_name == "quicksync" && !encoder_rebuilds_for_bitrate(encoder_name, video_format)) {
      return std::min(ceiling_kbps, rate_multiplier(start_kbps) * 0x10000 - 1);
    }
    return start_kbps;
  }

  /**
   * @brief 自動碼率的 VR 場次：從 start_kbps（client 的設定）起跑、上限是 ceiling_kbps（vr_abr_ceiling_kbps，預設 150 Mbps）。
   *
   * 改碼率要重建的編碼器（AMF、Media Foundation、Quick Sync 的 AV1）照上限建立時，開場兩秒都用上限的碼率在送，然後重建一次
   * 才降到起跑值；直接照起跑值建立，就是那次重建之後的狀態。Quick Sync 的 H.264／HEVC 能直接改，但 150 Mbps 降到一般的起跑值
   * 會跨過倍數，一樣要重建，所以只開到降得回來的最高值。
   *
   * 其他一律照舊用上限建立。只認 Windows 的這三個名字，因為 encoder_name 是探測選到的編碼器，不一定是這一場真的在編的：
   * Linux 的 VR 永遠用 CUDA 直送 NVENC（level 照建立時的碼率定），主機選到 vaapi 也一樣；video_format 3（PyroWave）也不經過它。
   * Windows 上走自己的 runtime 的場次同樣是 CUDA，呼叫端不會給起跑值（stream.cpp）。
   */
  constexpr int vr_open_kbps(std::string_view encoder_name, int video_format, int start_kbps, int ceiling_kbps) {
    const bool follows_choice = encoder_name == "quicksync" || encoder_name == "amdvce" || encoder_name == "mediafoundation";
    if (follows_choice && video_format >= 0 && video_format <= 2) {
      return open_kbps(encoder_name, video_format, start_kbps, ceiling_kbps);
    }
    return ceiling_kbps;
  }
}  // namespace video::qsv_rebuild
