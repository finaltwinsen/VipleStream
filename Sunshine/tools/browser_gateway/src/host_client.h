/**
 * @file host_client.h
 * @brief 對本機 server 的 HTTP（127.0.0.1，帶 X-Viple-Browser）。每個呼叫都是同步的，只能在工作執行緒上用。
 */
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gw {
  struct http_reply_t {
    int status {};  ///< 0＝連不上或逾時
    std::string body;
  };

  struct server_info_t {
    std::string hostname;
    std::string app_version;
    std::string gfe_version;
    int codec_mode_support {};
    int current_app {};
    std::string owner_name;
    bool owned {};  ///< 進行中的應用程式是閘道自己開的
    bool has_owner {};
    int display_w {};  ///< 主機螢幕給得出的最大畫面；0＝不知道（例如 Linux 會照要的大小另開虛擬螢幕）
    int display_h {};
    int display_hz {};
    bool soft_encoder {};  ///< 只能用處理器編碼
    bool keys_off {};  ///< 主機設定關掉了鍵盤：封包照收但不執行
    bool mouse_off {};  ///< 滑鼠與觸控
    bool pad_off {};  ///< 手把
  };

  struct app_t {
    int id {};
    std::string title;
    std::string source;  ///< 空＝沒有來源（手動加入的 app）
    std::int64_t last_played {};  ///< 上次遊玩的時間（Unix 秒）；0＝沒有
    std::int64_t playtime {};  ///< 累計遊玩時間（分鐘）；0＝沒有
    std::vector<std::string> aliases;  ///< §LOCNAMES：各語言名稱（只有名稱，照主機輸出順序；沒有就空）
  };

  struct launch_params_t {
    int app {};
    int width {};
    int height {};
    int fps {};
    bool takeover {};
    int motion_codec {-1};  ///< 要動態向量時是編碼的代號（0 H.264、1 HEVC、2 AV1），不要時 -1
    std::array<uint8_t, 16> ri_key {};
    int32_t ri_key_id {};
    int surround_audio_info {};
    bool client_cursor {};  ///< §CLIENT-CURSOR：頁面要自己顯示游標時在 /launch、/resume 帶 clientCursor=1
    std::string extra_query;  ///< LiGetLaunchUrlQueryParameters()
  };

  struct launch_result_t {
    bool ok {};
    bool busy {};  ///< 別人在用，要接管才行
    int status {};
    std::string message;  ///< server 的說明；可能含裝置名稱，不寫進 log
    std::string owner;
    std::string session_url;
    bool client_cursor {};  ///< §CLIENT-CURSOR：主機回 <VipleStreamClientCursor>1 才算協商成功（舊主機或沒協商時是 false）
  };

  struct bitrate_reply_t {
    int status {};  ///< HTTP 狀態碼；0＝連不上
    int kbps {};  ///< 實際套用的；host 會合併太密的調升，不一定等於要求的。0＝沒說
    int max_kbps {};  ///< host 允許的上限；0＝沒說
    int fps {};  ///< host 現在每秒送幾張；0＝沒說（舊的主機不能中途改）
  };

  // 解析（測試直接用）
  bitrate_reply_t parse_bitrate(const http_reply_t &reply);
  /// 只有 200 且明確說可以才算；連不上、逾時、看不懂都是不可以
  bool parse_otp(const http_reply_t &reply);

  /// 驗證器的狀態。off＝不用輸入；locked＝誰都登入不了；unknown＝問不到，不可以當成 off
  enum class otp_state_e {
    unknown,
    off,
    on,
    locked
  };
  otp_state_e parse_otp_state(const http_reply_t &reply);
  std::optional<server_info_t> parse_server_info(std::string_view xml);
  std::optional<std::vector<app_t>> parse_app_list(std::string_view xml);
  launch_result_t parse_launch(const http_reply_t &reply);
  std::string launch_target(std::string_view verb, const launch_params_t &p);

  /// 照檔頭判斷封面的格式；不是 PNG 或 JPEG 就回空字串（主機給的其他東西不轉給瀏覽器）
  std::string_view image_type(std::string_view file);

  class host_client_t {
  public:
    host_client_t(uint16_t http_port, std::string token);

    std::optional<server_info_t> server_info() const;
    std::optional<std::vector<app_t>> app_list() const;
    std::optional<std::string> app_art(int id) const;  ///< PNG 或 JPEG（見 image_type）
    /// verb＝launch 或 resume
    launch_result_t launch(std::string_view verb, const launch_params_t &p) const;
    bool cancel() const;
    bitrate_reply_t set_bitrate(int kbps, int fps) const;  ///< fps 是 0 就不提
    otp_state_e otp_state() const;
    /// 驗證器的 6 位數對不對。密鑰只有 server 有；可以的話這一組就用掉了，不能再問第二次
    bool verify_otp(const std::string &code) const;
    /// §TS-ALWAYS：請主機對這個 Tailscale IPv4 位址走 keep_direct；回 HTTP 狀態碼，0＝連不上或逾時
    int keep_direct(const std::string &ip) const;

  private:
    http_reply_t get(const std::string &target, int timeout_ms, size_t max_body, const std::string &otp = {}) const;

    uint16_t port;
    std::string token;
  };
}  // namespace gw
