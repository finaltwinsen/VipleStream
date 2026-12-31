/**
 * @file moonlight_session.h
 * @brief 用 moonlight-common-c 當本機 server 的 client。這個函式庫是全域狀態，一個行程只能有一場。
 */
#pragma once

#include "backend.h"
#include "host_client.h"
#include "input_queue.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace gw {
  class moonlight_session_t final: public stream_backend_t {
  public:
    explicit moonlight_session_t(const host_client_t &host);
    ~moonlight_session_t() override;

    void start(stream_request_t request, stream_events_t events) override;
    void stop(bool quit_app) override;
    void request_idr() override;
    void set_bitrate(int kbps, int fps) override;
    void client_cursor_draw(bool client_draws) override;

    void mouse_move(int16_t dx, int16_t dy) override;
    void mouse_position(uint16_t x, uint16_t y) override;
    void mouse_button(uint8_t button, bool down) override;
    void scroll(int16_t dy, int16_t dx) override;
    void key(uint16_t vk, bool down, uint8_t mods) override;
    void touch(touch_e ev, uint32_t id, float x, float y, float pressure) override;
    void pad_arrival(uint8_t slot, uint16_t mask, uint8_t type, bool rumble) override;
    void pad_state(uint8_t slot, uint16_t mask, const pad_state_t &state) override;
    void text(int conn, std::string_view utf8) override;
    void cancel_text(int conn) override;

  private:
    struct callbacks_t;  ///< common-c 的 C 回呼
    friend struct callbacks_t;

    void run();
    stream_end_t session();
    std::optional<stream_end_t> launch(struct launch_params_t &params, struct launch_result_t &result, const server_info_t &info);
    void set_live(bool on);
    void feed();
    void enqueue(input_event_t event);
    bool deliver(const input_event_t &event);
    int emulate_touch(const input_event_t &event);

    const host_client_t &host;
    std::thread worker;

    std::mutex control;  ///< 保護下面這一組
    std::condition_variable wake;
    bool stop_requested {};
    bool quit_requested {};
    bool terminated {};
    int terminate_code {};
    int wanted_kbps {};  ///< 0＝沒有要改
    int wanted_fps {};  ///< 跟著碼率一起送

    std::mutex input;  ///< LiSend* 與 LiStopConnection 不能同時跑
    bool live {};
    bool cursor_client_draws {};  ///< §CLIENT-CURSOR：最後一次要求主機「影像裡不要畫」（true＝頁面自己畫）
    input_queue_t queue;
    std::condition_variable queue_wake;
    std::thread feeder;  ///< 佇列裡還有東西時每 10 毫秒試一次
    bool touch_unsupported {};
    std::optional<uint32_t> mouse_finger;

    // 只在開始前寫、結束後清
    stream_request_t request;
    stream_events_t events;
    codec_e codec {};
    uint16_t audio_seq {};
  };
}  // namespace gw
