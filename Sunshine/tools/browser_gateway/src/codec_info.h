/**
 * @file codec_info.h
 * @brief 編碼種類，以及從關鍵幀讀出瀏覽器 VideoDecoder 要的 codec 字串。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace gw {
  enum class codec_e {
    h264,
    hevc,
    av1
  };

  std::string_view codec_name(codec_e codec);
  std::optional<codec_e> codec_from_name(std::string_view name);

  /**
   * @brief 從關鍵幀的 SPS／sequence header 組出 WebCodecs 的 codec 字串（avc1.64002a、hev1.1.6.L120.B0、av01.0.08M.08）。
   *
   * 照實際的位元流講，不照請求的解析度猜：等級寫太低時有些瀏覽器的硬體解碼器會拒絕。讀不到時回一個保守的預設值。
   */
  std::string codec_string(codec_e codec, std::span<const uint8_t> key_frame);

  /// server 附在影像尾端的動態向量（格式見 Sunshine/src/flat_mv_wire.h）從哪裡開始；沒有就回影像長度
  size_t motion_offset(codec_e codec, std::span<const uint8_t> frame);

  /**
   * @brief 動態向量怎麼走。每一條 WebRTC 連線各自決定：answer 裡宣告了才跟影像一起走 RTP，沒宣告（舊頁面）走 DataChannel。
   */
  class motion_route_t {
  public:
    /// 新的 WebRTC 連線（重連、換設定、直連重試、觀看者換手）從 DataChannel 開始，等 answer 再說
    void reset() {
      rtp = false;
    }

    /// answer 時：requested＝start 有要補幀，declared＝瀏覽器在這一則 answer 說自己讀得到影像裡的向量
    void on_answer(bool requested, bool declared) {
      rtp = requested && declared;
    }

    /// true＝send_video 要送完整的位元流（含向量），不再 send_motion
    bool in_video(bool requested) const {
      return requested && rtp;
    }

  private:
    bool rtp {};
  };

  /// 走 RTP 的影像要送哪一段：in_video 為 true 時原封不動（三種格式的向量都留在尾端），不然切掉尾端向量交給 DataChannel
  std::span<const uint8_t> rtp_video_payload(codec_e codec, std::span<const uint8_t> frame, bool requested, bool in_video);

  /**
   * @brief 走 DataChannel 的向量要不要多送第二份：最近真的有掉包才送。
   *
   * 這條通道不重送，掉了那一張就補不出來，所以保守預設是多送一份：剛開場、剛換路、還沒收到完整的接收報告時
   * 都照舊送兩份。RTP 接收報告的累計掉包增加、或瀏覽器要求補送（NACK 增加）就記住時間；之後要收到序號有前進
   * 而且沒有再掉的報告，且離上次掉包滿 hold_ms，才恢復只送一份。向量跟影像走 RTP 時不經過這個判斷。
   */
  class motion_dup_t {
  public:
    static constexpr uint64_t hold_ms = 10000;  ///< 掉過包之後至少再送這麼久的兩份；平常報告 0.2 秒一份，流量小時可到 1.5 秒

    /// 新連線／換路：回到保守預設，等到乾淨的完整報告才只送一份
    void reset();
    /// RTP 接收報告：highest_seq、cumulative_lost 與 rtc_report_t 相同，now 是收到報告的時間
    void on_report(uint64_t now, uint16_t highest_seq, int32_t cumulative_lost);
    /// 其他確定掉包的跡象（例如瀏覽器要求補送）
    void on_loss(uint64_t now);
    /// true＝現在要送第二份
    bool needed() const;

  private:
    enum class state_e {
      unknown,  ///< 還沒有完整的報告：保守送兩份
      lossy,  ///< 最近有掉包：送兩份
      clean  ///< 有完整且沒有掉包的報告，也離上次掉包夠久了：只送一份
    };

    struct mark_t {
      uint16_t seq {};
      int32_t lost {};
    };

    state_e state {state_e::unknown};
    std::optional<mark_t> last;
    std::optional<uint64_t> loss_at;
  };

  /// 向量走 DataChannel 時，send_data 的 bufferedAmount 上限（send_data 用 <=）。聲音還沒走 RTP 時只能是 0：
  /// 通道裡有任何東西在等就丟，聲音才不會排在向量後面；聲音已經走 RTP 才放寬到約一張向量（<16 KB）。
  constexpr size_t motion_dc_buffer_limit(bool sound_over_rtp) {
    return sound_over_rtp ? 16 * 1024 - 1 : 0;
  }
}  // namespace gw
