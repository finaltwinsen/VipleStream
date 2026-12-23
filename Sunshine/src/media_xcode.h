/**
 * @file src/media_xcode.h
 * @brief VipleStream §MEDIA-XCODE（2026-12-18）：影片模式的即時轉檔（/viple/media/stream）。
 *
 * 連線太慢、原檔播不順時，client 改要轉檔過的串流：主機用隨附的精簡 FFmpeg（viple-ffmpeg，LGPL，獨立子行程，
 * 不連結進 server；Linux 沒有隨附檔或它不能用時退用系統的 ffmpeg）把分享資料夾裡的影片從指定秒數開始轉成
 * Matroska（影像＋AAC＋文字字幕照抄），邊轉邊用 chunked 送出。
 *
 *   - 子行程：Windows 用目前登入使用者的身分跑（server 是 SYSTEM；跟縮圖一樣，分享資料夾裡別人放的檔案不能用 SYSTEM 解析），
 *     放進 job（server 結束時一起結束），CPU 與 GPU 排程優先權都設成「低於標準」；Linux 直接跑、nice 10。
 *   - 編碼器順序 nvenc → qsv → amf →（Linux）vaapi → 軟體（AV1：SVT-AV1；Linux 系統的 ffmpeg 另有 x264），
 *     能不能用看啟動時的探測（在背景跑、結果快取）。第一個失敗（還沒送出任何資料前）就換下一個；
 *     解碼先用硬體（NVIDIA 用 NVDEC、畫面留在顯示卡；其他用 -hwaccel auto，見 pick_decode），失敗再改軟體解碼重試。
 *   - 同一個檔的串流清單會記住（logic::input_cache_t），轉檔中跳轉不必每次重新探測。
 *   - 同一台 client（配對 uuid）同時最多一條，新的請求會結束舊的；不同 client 合計最多 k_max_sessions 條。
 *   - client 斷線、或 k_idle_timeout 都沒讀走任何資料，就結束子行程。
 */
#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

#include "media_share.h"
#include "media_xcode_logic.h"

namespace media_xcode {

  constexpr int k_max_sessions = 2;  // 不同 client 合計
  constexpr int k_idle_timeout_sec = 120;  // 這麼久送不出任何資料（client 不讀）就結束

  /**
   * @brief 轉檔結果的送出端（nvhttp 用 Simple-Web-Server 的回應實作）。全部在轉檔執行緒上呼叫。
   */
  class writer_t {
  public:
    virtual ~writer_t() = default;
    /// 第一段資料之前呼叫一次：寫 200 與表頭（X-Viple-Start＝實際起點秒）
    virtual void begin(double actual_start) = 0;
    /// 還沒 begin 就失敗：回這個 HTTP 狀態（503 轉檔器不能用、500 其他）
    virtual void fail(int status, const std::string &reason) = 0;
    /// 送一段並等它送出；false＝client 斷線或閒置逾時（之後不會再呼叫）
    virtual bool write(const char *data, std::size_t n) = 0;
    /// 正常結束（chunked 的結尾段）
    virtual void finish() = 0;
    /// write 回 false 的原因（log 用，例如 "client closed"、"idle timeout"）
    virtual std::string error() const = 0;
    /// 從別的執行緒叫正在等送出的 write 立刻回 false（換新請求、server 停止）
    virtual void abort() = 0;
  };

  /// 啟動時呼叫：在背景探測轉檔器與能用的編碼器（已經探測過或正在探測就不做）
  void start_probe();

  /// /viple/media/roots 的 <Transcode> 內容（"hevc,av1,h264" 的子集合）；探測還沒完成或不能轉檔時是空字串。
  /// 上一次因為沒有登入的使用者而探測失敗時，會在背景再試（最多每分鐘一次）
  std::string capabilities();

  /**
   * @brief 受理一條轉檔串流。file 必須是 media_share::open_external_file 開好、已驗證過的 handle，轉檔期間由這裡持有；
   * 不再用路徑重開原檔。參數見 media_xcode_logic.h 的 parse_request。
   * @return 0＝已受理（之後由背景執行緒透過 writer 回應）；否則是要直接回的 HTTP 狀態（409 正忙、503 轉檔器不能用）
   */
  int start_stream(const std::string &client_uuid, media_share::file_t file, const logic::request_t &req, std::unique_ptr<writer_t> writer);

  /// HTTPS 伺服器停下之後呼叫：結束所有轉檔並等執行緒收尾（writer 持有的回應物件要在伺服器解構前釋放）
  void shutdown();

}  // namespace media_xcode
