/**
 * @file controller.h
 * @brief 場次的主控：誰在看、誰是遙控器、什麼時候啟動與停止、影音走哪一條、碼率。全部在主執行緒上跑。
 */
#pragma once

#include "audio_convert.h"
#include "auth.h"
#include "backend.h"
#include "early_frames.h"
#include "local_cursor.h"
#include "rate_control.h"
#include "rtc_audio.h"
#include "rtc_peer.h"
#include "rtc_video.h"
#include "ws_transport.h"

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <vector>

namespace gw {
  class timer_resolution_t;

  class controller_t {
  public:
    static constexpr uint64_t viewer_grace_ms = 20000;  ///< 換基地台、過隧道：這段時間內回來就接著看，不重開遊戲
    static constexpr uint64_t remote_grace_ms = 10000;  ///< 沒有場次時遙控器先等一下（換設定時場次會短暫消失）
    static constexpr size_t max_remotes = 4;

    controller_t(boost::asio::io_context &io, stream_backend_t &backend, auth_t &auth, rtc_config_t rtc, timer_resolution_t *timer_resolution = nullptr);
    ~controller_t();

    /// address＝瀏覽器自己的位址（direct_address），不確定時是空的；network＝它從哪個網路來（client_source），不知道時是空的
    void add_connection(std::shared_ptr<ws_link_t> link, device_t device, std::string address, std::string network);
    /// §TS-ALWAYS：連線集合有變動時通知（新增或關掉）；只在主執行緒呼叫
    void set_connection_listener(std::function<void()> listener) {
      connection_listener = std::move(listener);
    }
    /// 目前所有連線的瀏覽器位址（每條一筆，可能有重複或空字串；呼叫端自己過濾／去重）
    std::vector<std::string> connection_addresses() const {
      std::vector<std::string> addresses;
      addresses.reserve(conns.size());
      for (const auto &[id, c] : conns) {
        if (!c.address.empty()) {
          addresses.push_back(c.address);
        }
      }
      return addresses;
    }
    /// 正在看的瀏覽器的名稱（別的裝置在看才回傳）
    std::optional<std::string> viewer_name(std::string_view except_device) const;
    /// 用這一次登入（device_t::login）連上來的還有沒有人在
    bool connected_with(std::string_view login) const;
    /// 撤銷：馬上斷掉這個裝置的所有連線
    void drop_device(std::string_view id);

    void shutdown();

    bool idle() const {
      return state == state_e::idle;
    }

  private:
    enum class state_e {
      idle,
      starting,
      streaming,
      stopping
    };

    enum class role_e {
      none,
      view,
      remote
    };

    struct conn_t {
      std::shared_ptr<ws_link_t> link;
      device_t device;
      std::string address;
      std::string network;
      role_e role {role_e::none};
      int invalid {};
      uint64_t since {};
      uint64_t heard {};  ///< 上一次收到這條連線的東西（含 ping）
      bool muted {};  ///< 太久沒聲音，已經替它放開按住的東西
      double notes {40};  ///< 還能寫幾行頁面紀錄
      uint64_t noted {};
      bool plain_audio {};  ///< 這個瀏覽器沒有 Opus 解碼器：聲音先在這裡解開再送
    };

    enum class transport_e {
      auto_,
      ws,
      rtc
    };

    struct start_t {
      stream_request_t req;
      bool adaptive {true};
      int entry_kbps {};  ///< 經過入口（WebSocket）時的上限；req.limit_kbps 是直連時的，兩者取大的
      int from_kbps {};  ///< 瀏覽器記得的上次線路能力；0＝不知道
      int from_direct_kbps {};  ///< 同上，直連的
      transport_e transport {transport_e::auto_};
    };

    enum class rtc_state_e {
      off,
      connecting,  ///< 等 ICE／DTLS
      wait_key,  ///< 通了，等關鍵幀才開始送
      probing,  ///< 兩條都送，等瀏覽器證明 WebRTC 的畫面真的出來
      active,
      audio_only  ///< 頁面用 audioOnly 留著只有 DataChannel 的連線：影像留在 WebSocket，聲音走它
    };

    struct rtc_link_t {
      rtc_state_e state {rtc_state_e::off};
      std::unique_ptr<rtc_peer_t> peer;
      bool data_only {};  ///< 頁面說它的 WebRTC 不收這種影像：這一場之後都只提 DataChannel
      bool audio_only {};  ///< answer 帶 audioOnly 且影像沒有 H.264；自動碼率照 WebSocket 算
      audio_only_route_t audio_route;  ///< 只有 DataChannel 時聲音走哪條（切換期兩邊都送）
      bool video_dc {};  ///< answer 帶 videoDc 且談成 audioOnly：影像也走 DataChannel（設定預設關）
      video_dc_route_t video_route;  ///< 影像路線（切換期兩邊都送）；退回不影響聲音
      video_dc_counts_t counted_video;  ///< 每 30 秒一行的差分起點
      uint64_t video_drop_logged {};
      uint64_t generation {};  ///< 舊連線晚到的回呼用這個認出來丟掉
      uint64_t since {};
      std::optional<uint64_t> retry_at;
      rtc_retry_t retry;
      bool gave_up {};
      std::optional<uint64_t> answered_at;  ///< 瀏覽器回了 answer，打洞從這時候開始
      uint64_t candidate_at {};  ///< 最後一個送達的候選（本機或瀏覽器的）時間；晚到時多等一小段
      bool path {};  ///< 找到通的路了
      std::map<std::string, int> own_kinds;  ///< 兩邊各有哪幾種候選（candidate_kind），接不通時寫進 log
      std::map<std::string, int> their_kinds;
      report_summary_t summary;  ///< 每 30 秒一行的統計
      rtc_counts_t counted;
      uint64_t summary_at {};
      std::optional<uint16_t> key_seq;
      bool key_received {};
      rtc_health_t health;
      loss_meter_t loss;
      motion_dup_t motion_dup;  ///< DataChannel 向量的第二份要不要送：最近有掉包才送
      uint64_t motion_nacks {};  ///< 上次看到的 RTP 補送要求次數；增加也是掉包跡象
      std::optional<bool> motion_dup_logged;  ///< 上次記下的第二份向量狀態，變了才寫一行
      /// 影像走 RTP 時沒有我們的標頭，改用接收報告裡的最高序號對回送出時間，延遲與送達量的算法就和 WebSocket 那條一樣
      send_clock_t clock;
      std::deque<std::pair<uint16_t, uint32_t>> frames;  ///< 每一幀最後一個封包的序號與送出時間
      uint64_t sent_frames {};  ///< 真的交給 WebRTC 的；自己停送的那些不能算成「送了卻沒解出來」
      int64_t queue {};
      uint64_t queue_at {};
      motion_route_t motion;  ///< 向量跟影像走 RTP 還是走 DataChannel；每條連線等 answer 宣告
    };

    void on_text(int id, std::string_view text);
    void on_binary(int id, std::span<const uint8_t> data, via_e via = via_e::ws);
    void on_closed(int id);
    void invalid(int id);

    void on_start(int id, const nlohmann::json &m);
    void on_join(int id);
    void on_stop(int id, bool quit);
    void on_feedback(const nlohmann::json &m);
    void on_note(conn_t &c, std::string_view note);
    void heard_from(int id, conn_t &c);
    void leave_direct(uint64_t now);
    void on_rtc_report(const rtc_report_t &r);
    void adjust_rate(const feedback_t &fb);

    void begin_session();
    void stop_session(bool quit);
    void attach_viewer();
    void detach_viewer();
    void on_stage(const char *stage);
    void on_format(codec_e codec, int width, int height, int fps);
    void on_video(video_frame_t frame);
    void on_audio(shared_bytes_t packet);
    void on_rumble(uint8_t slot, uint16_t low, uint16_t high);
    void on_cursor(cursor_e now);
    void send_cursor();
    void on_client_cursor_state(client_cursor_state_t now);
    void on_client_cursor_chunk(client_cursor_chunk_t chunk);
    void send_cursor_shape(const client_cursor_shape_t &shape);
    void send_client_cursor_state(const client_cursor_state_t &now);
    /// 送 0x5517 給主機；跟上次送的相同就略過（頁面來的 cdraw 與閘道自己送的「要畫」都走這裡）。
    void send_cursor_draw(bool client_draws);
    void on_ended(const stream_end_t &end);

    void ask_key(uint64_t now);
    void send_video_info();
    void apply_rate();
    void on_host_rate(int applied_kbps, int max_kbps, int host_fps);
    void adjust_frames(uint64_t now);
    int64_t rtc_backlog(uint64_t now);

    void rtc_reset();
    void rtc_begin(uint64_t now);
    void rtc_drop(uint64_t now, const char *reason, bool retry);
    void rtc_activate(uint64_t now);
    void rtc_summary(uint64_t now);
    void rtc_video_summary(uint64_t now);
    void rtc_tick(uint64_t now);
    bool ws_video_wanted() const;
    void hold_timer();
    void release_timer();

    void tick();
    void every_second(uint64_t now);
    void check_revoked();
    void send(int id, const nlohmann::json &m, control_e kind = control_e::normal, int latest = 0);
    void end(int id, std::string_view code, std::string_view message = {}, std::string_view owner = {});
    void notify_connections_changed() {
      if (connection_listener) {
        connection_listener();
      }
    }
    conn_t *find(int id);
    size_t remote_count() const;

    boost::asio::io_context &io;
    stream_backend_t &backend;
    auth_t &auth;
    rtc_config_t rtc_config;
    boost::asio::steady_timer timer;
    input_hub_t inputs;

    std::map<int, conn_t> conns;
    std::function<void()> connection_listener;  ///< §TS-ALWAYS：連線集合變動時通知 http_server（只給 keep_direct 用）
    int next_id {1};
    bool closing {};
    timer_resolution_t *timer_resolution {};
    bool timer_held {};

    state_e state {state_e::idle};
    uint64_t idle_since {};
    uint64_t session {};  ///< 第幾場；晚到的事件用這個丟掉
    start_t want;  ///< 目前這位觀看者要的
    start_t running;  ///< 實際在跑的
    bool restart {};  ///< 停下來之後要照 want 再開
    int viewer {};  ///< 0＝沒有人在看
    std::optional<uint64_t> grace_until;
    std::string viewer_label;
    std::string viewer_device;  ///< 寬限期間還記得是誰，別的裝置才不會無聲搶走

    codec_e codec {};
    int width {};
    int height {};
    int fps {};
    int host_fps {};  ///< 主機現在真的每秒送幾張：碼率撐不起時會減半
    int wanted_fps {};
    int wanted_kbps {};
    std::string codec_text;
    bool info_sent {};
    const char *stage {"launching"};
    cursor_e cursor {cursor_e::unknown};
    local_cursor_t local_cursor;  ///< §CLIENT-CURSOR：0x5516 形狀組裝、快取與轉發決定（規則見 local_cursor.h）
    cursor_draw_t cursor_draw;  ///< 上次送給主機的「游標誰畫」

    bool key_wanted {};
    std::optional<uint64_t> key_asked;
    std::optional<uint64_t> key_since;  ///< 從什麼時候起在等關鍵幀
    uint64_t key_logged {};
    rate_controller_t rate;
    frame_rule_t frames;
    direct_memory_t direct_memory;
    int direct_kbps {};  ///< 走直連時的碼率上限；經過入口時用 running.entry_kbps
    std::unique_ptr<audio_convert_t> converter;  ///< 有人要才建
    send_clock_t clock;
    ws_video_gate_t gate;
    rtc_link_t rtc;
    bool ws_fallback {};  ///< transport=rtc 但一直接不通：改走 WebSocket
    early_frames_t early_frames;  ///< stage streaming 之前先到的影像，等 attach_viewer() 後再送

    uint64_t second_at {};
    uint64_t revoke_at {};
    uint64_t sent_bytes {};
    uint32_t sent_frames {};
    int last_rtt {};
    int min_rtt {};  ///< 這一場最小的來回時間（0＝還沒量到），算送出緩衝用
    uint32_t last_host_frame {};  ///< stats 帶出去給頁面：判斷 DataChannel 是不是真的停了（靜止畫面也要分得出來）
  };
}  // namespace gw
