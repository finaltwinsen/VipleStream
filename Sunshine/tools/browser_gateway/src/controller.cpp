/**
 * @file controller.cpp
 */
#include "controller.h"

#include "admission.h"
#include "log.h"
#include "rtc_timing.h"
#include "timer_resolution.h"

#include <algorithm>
#include <boost/asio/post.hpp>
#include <cmath>
#include <nlohmann/json.hpp>
#include <utility>

namespace gw {
  namespace {
    using json = nlohmann::json;
    namespace net = boost::asio;

    constexpr uint64_t tick_ms = 250;
    constexpr uint64_t role_timeout_ms = 15000;
    /// 頁面每 2 秒一定有 ping。這麼久沒收到＝網路斷了，按住的鍵要先放開（連線逾時要 30 秒，角色會一直往前走）。
    /// 代價：只是卡住幾秒又恢復時，還按著的鍵要重按一次。
    constexpr uint64_t input_silence_ms = 5000;
    constexpr uint64_t key_interval_ms = 500;
    constexpr uint64_t rtc_connect_ms = 20000;
    constexpr uint64_t rtc_only_ms = 10000;  ///< 指定 WebRTC 卻接不通：不能一直黑畫面
    constexpr uint64_t rtc_probe_ms = 2500;
    constexpr uint64_t rtc_summary_ms = 30000;
    constexpr uint64_t rtc_summary_min_ms = 5000;  ///< 收掉時還沒滿 30 秒的那一段，太短就不印
    constexpr int max_invalid = 100;
    constexpr size_t max_text_chars = 1000;

    /// 數字欄位：不是數字、不是有限值、超出範圍都算壞訊息
    std::optional<int> number(const json &m, const char *name, int low, int high) {
      const auto it = m.find(name);
      if (it == m.end() || !it->is_number()) {
        return std::nullopt;
      }
      const double v = it->get<double>();
      if (!std::isfinite(v) || v < low || v > high) {
        return std::nullopt;
      }
      return static_cast<int>(v);
    }

    bool flag(const json &m, const char *name, bool fallback = false) {
      const auto it = m.find(name);
      return it != m.end() && it->is_boolean() ? it->get<bool>() : fallback;
    }

    std::string text(const json &m, const char *name) {
      const auto it = m.find(name);
      return it != m.end() && it->is_string() ? it->get<std::string>() : std::string {};
    }

    void put_u32(uint8_t *p, uint32_t v) {
      for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<uint8_t>(v >> (8 * i));
      }
    }

    void count_kind(std::map<std::string, int> &kinds, std::string_view candidate) {
      if (const auto kind = candidate_kind(candidate); !kind.empty()) {
        ++kinds[kind];
      }
    }

    std::string kinds_text(const std::map<std::string, int> &kinds) {
      std::string s;
      for (const auto &[kind, n] : kinds) {
        s += (s.empty() ? "" : ",") + kind + ":" + std::to_string(n);
      }
      return s.empty() ? "none" : s;
    }
  }  // namespace

  controller_t::controller_t(net::io_context &context, stream_backend_t &source, auth_t &devices, rtc_config_t rtc_settings, timer_resolution_t *timer):
      io {context},
      backend {source},
      auth {devices},
      rtc_config {std::move(rtc_settings)},
      timer {context},
      inputs {source},
      timer_resolution {timer},
      idle_since {now_ms()} {
    tick();
  }

  controller_t::~controller_t() {
    release_timer();
  }

  // ── 連線 ─────────────────────────────────────────────────────────────────

  void controller_t::add_connection(std::shared_ptr<ws_link_t> link, device_t device, std::string address, std::string network) {
    if (closing) {
      return;
    }
    const int id = next_id++;
    conns[id] = {link, std::move(device), std::move(address), std::move(network), role_e::none, 0, now_ms(), now_ms(), false};
    ws_events_t ev;
    ev.text = [this, id](std::string_view m) {
      on_text(id, m);
    };
    ev.binary = [this, id](std::span<const uint8_t> m) {
      on_binary(id, m);
    };
    ev.closed = [this, id] {
      on_closed(id);
    };
    link->start(std::move(ev));
    notify_connections_changed();
  }

  controller_t::conn_t *controller_t::find(int id) {
    const auto it = conns.find(id);
    return it == conns.end() ? nullptr : &it->second;
  }

  size_t controller_t::remote_count() const {
    return static_cast<size_t>(std::count_if(conns.begin(), conns.end(), [](const auto &c) {
      return c.second.role == role_e::remote;
    }));
  }

  std::optional<std::string> controller_t::viewer_name(std::string_view except_device) const {
    if (state == state_e::idle || viewer_device.empty() || viewer_device == except_device) {
      return std::nullopt;
    }
    return viewer_label;
  }

  void controller_t::send(int id, const json &m, control_e kind, int latest) {
    if (auto *c = find(id)) {
      c->link->send_text(m.dump(-1, ' ', false, json::error_handler_t::replace), kind, latest);
    }
  }

  void controller_t::end(int id, std::string_view code, std::string_view message, std::string_view owner) {
    auto *c = find(id);
    if (!c) {
      return;
    }
    json m {{"t", "end"}, {"code", code}, {"msg", message}};
    if (!owner.empty()) {
      m["owner"] = owner;
    }
    send(id, m, control_e::must);
    // 從這裡起就當它不在了：關閉途中送來的東西不再處理
    const auto link = c->link;
    inputs.remove(id);
    if (id == viewer) {
      detach_viewer();
    }
    conns.erase(id);
    link->close();
    notify_connections_changed();
  }

  void controller_t::invalid(int id) {
    auto *c = find(id);
    if (c && ++c->invalid > max_invalid) {
      log::print(log::warning, "[ws] too many invalid messages; closing the connection");
      end(id, "error", "protocol");
    }
  }

  void controller_t::on_closed(int id) {
    if (!find(id)) {
      return;
    }
    inputs.remove(id);
    conns.erase(id);
    if (id == viewer) {
      detach_viewer();
      if (state == state_e::starting || state == state_e::streaming) {
        grace_until = now_ms() + viewer_grace_ms;
        log::print(log::info, "[session] viewer disconnected; keeping the session for {} s", viewer_grace_ms / 1000);
      } else {
        restart = false;
      }
    }
    notify_connections_changed();
  }

  void controller_t::heard_from(int id, conn_t &c) {
    const auto now = now_ms();
    if (c.muted && id == viewer) {
      log::print(log::info, "[session] the viewer is back after {} ms", now - c.heard);
    }
    c.heard = now;
    c.muted = false;
  }

  void controller_t::on_note(conn_t &c, std::string_view note) {
    const auto now = now_ms();
    c.notes = std::min(c.notes + static_cast<double>(now - c.noted) / 2000, 40.0);
    c.noted = now;
    if (c.role == role_e::none || c.notes < 1) {
      return;
    }
    --c.notes;
    log::print(log::info, "[page] {}", clean_note(note));
  }

  void controller_t::on_text(int id, std::string_view raw) {
    auto *from = find(id);
    if (!from) {
      return;
    }
    heard_from(id, *from);
    const auto m = json::parse(raw, nullptr, false);
    if (!m.is_object()) {
      invalid(id);
      return;
    }
    const auto type = text(m, "t");
    if (type == "ping") {
      const auto it = m.find("id");
      if (it == m.end() || !it->is_number()) {
        invalid(id);
        return;
      }
      send(id, {{"t", "pong"}, {"id", *it}});
      return;
    }
    if (type == "start") {
      on_start(id, m);
      return;
    }
    if (type == "join") {
      on_join(id);
      return;
    }
    if (type == "stop") {
      on_stop(id, flag(m, "quit"));
      return;
    }
    if (type == "log") {
      on_note(*from, text(m, "e"));
      return;
    }
    const auto role = find(id)->role;
    if (type == "text" && role != role_e::none) {
      const auto s = text(m, "s");
      if (s.empty() || !valid_utf8(s) || utf8_length(s) > max_text_chars) {
        invalid(id);
      } else {
        inputs.text(id, s);
      }
      return;
    }
    if (role == role_e::view && id == viewer) {
      if (type == "fb") {
        on_feedback(m);
        return;
      }
      if (type == "idr") {
        ask_key(now_ms());
        return;
      }
      if (type == "video") {
        // 相容頁影像走 DataChannel（只有 videoDc 談成的連線）：
        // dc＝頁面證實連續收齊才停 WebSocket 影像；ws＝改回 WebSocket，這一場不再試，只停影像不影響聲音；
        // nack＝一次合併要補的片（幀號, 片號），同一片最多要兩次是頁面那邊管的
        const auto f = text(m, "f");
        if (f == "dc") {
          if (rtc.peer && rtc.video_dc && rtc.video_route.confirm_dc()) {
            log::print(log::info, "[rtc] video dc confirmed; websocket video stopped");
          }
          return;
        }
        if (f == "ws") {
          if (rtc.peer && rtc.video_dc && rtc.video_route.fallback_ws()) {
            log::print(log::info, "[rtc] video dc back on WebSocket");
          }
          return;
        }
        if (f == "nack") {
          const auto it = m.find("p");
          if (it == m.end() || !it->is_array() || it->size() > 2048) {
            invalid(id);
            return;
          }
          std::vector<std::pair<uint32_t, uint16_t>> requests;
          requests.reserve(it->size());
          for (const auto &item : *it) {
            if (!item.is_array() || item.size() != 2 || !item[0].is_number() || !item[1].is_number()) {
              invalid(id);
              return;
            }
            const double frame = item[0].get<double>();
            const double piece = item[1].get<double>();
            if (!std::isfinite(frame) || !std::isfinite(piece) || frame < 0 || frame > 4294967295.0 || piece < 0 || piece > 65535 ||
                std::floor(frame) != frame || std::floor(piece) != piece) {
              invalid(id);
              return;
            }
            requests.emplace_back(static_cast<uint32_t>(frame), static_cast<uint16_t>(piece));
          }
          if (rtc.peer && rtc.video_dc && rtc.video_route.dc()) {
            rtc.peer->resend_video_dc(requests);
          }
          return;
        }
        return;
      }
      if (type == "cdraw") {
        // §CLIENT-CURSOR：頁面換好（或換掉）本機指標後才送。off 不是 bool 就是壞訊息，照 invalid 計數；
        // 值跟上次送給主機的相同就略過（cursor_draw 裡擋），所以連續重複送不會變成控制封包洪水。
        const auto it = m.find("off");
        if (it == m.end() || !it->is_boolean()) {
          invalid(id);
          return;
        }
        if (const auto value = cursor_draw.page(it->get<bool>())) {
          backend.client_cursor_draw(*value);
        }
        return;
      }
      if (type == "audio") {
        auto &c = *find(id);
        if (text(m, "f") == "rtp") {
          if (rtc.peer) {
            rtc.peer->audio_arrived();
          }
          return;
        }
        if (text(m, "f") == "dc") {
          // 只有 DataChannel 的連線：頁面說通道開了而且真的收到聲音，才停掉 WebSocket 的聲音
          if (rtc.peer && rtc.audio_only && rtc.audio_route.confirm_dc()) {
            log::print(log::info, "[rtc] sound goes over DataChannel");
          }
          return;
        }
        if (text(m, "f") == "both") {
          // 頁面一陣子沒收到聲音：可能只是主機沒出聲。兩邊都送，讓它分得出是不是通道壞了
          if (rtc.peer && rtc.audio_only) {
            rtc.audio_route.recheck();
          }
          return;
        }
        if (text(m, "f") == "ws") {
          // 通道斷掉或 500 毫秒沒收到聲音：改回 WebSocket；重試間隔照 rtc_retry_t 退避
          if (rtc.peer && rtc.audio_only) {
            if (rtc.audio_route.fallback_ws()) {
              log::print(log::info, "[rtc] sound back on WebSocket");
            }
            rtc_drop(now_ms(), "audio fallback", true);
          }
          return;
        }
        if (text(m, "f") == "adpcm" && !std::exchange(c.plain_audio, true)) {
          converter = std::make_unique<audio_convert_t>();  // 重新連上時中間隔了一段，解碼器的狀態不可以接著用
          log::print(log::info, "[session] the browser has no Opus decoder; audio is decoded here{}", *converter ? "" : " (failed to start)");
        }
        return;
      }
      if (type == "answer") {
        if (rtc.state == rtc_state_e::connecting) {
          if (!rtc.data_only && flag(m, "audioOnly") && text(m, "sdp").empty()) {
            // 拒絕影像那一段的答覆在舊 Firefox 上連不起來（候選都掛在被拒絕的那一段）：重提一個只有 DataChannel 的
            log::print(log::info, "[rtc] the browser takes no video here; offering data channels only");
            rtc.data_only = true;
            rtc_begin(now_ms());
            return;
          }
          if (rtc.peer->answer(text(m, "sdp"), flag(m, "audioOnly"), flag(m, "videoDc"))) {
            if (!rtc.answered_at) {
              rtc.audio_only = rtc.peer->audio_only();
              rtc.video_dc = rtc.peer->video_dc();
              if (rtc.audio_only) {
                rtc.audio_route.begin();  // 切換期 WebSocket 與 DataChannel 兩邊都送
                if (rtc.video_dc && rtc.video_route.begin()) {
                  log::print(log::info, "[rtc] audio only: video dc probing");
                } else {
                  log::print(log::info, "[rtc] audio only: video stays on WebSocket");
                }
              } else {
                // 舊頁面的 answer 沒有這個欄位，照舊走 DataChannel；新的頁面只在真的掛上影像 transform 才說
                rtc.motion.on_answer(running.req.motion, flag(m, "motionRtp"));
                if (rtc.motion.in_video(running.req.motion)) {
                  log::print(log::info, "[rtc] motion travels with the video");
                }
              }
              rtc.answered_at = now_ms();
            }
          } else {
            rtc.gave_up = true;  // 瀏覽器不收這個編碼：再試一次也一樣
            rtc_drop(now_ms(), "answer rejected", false);
          }
        }
        return;
      }
      if (type == "ice") {
        if (rtc.peer) {
          count_kind(rtc.their_kinds, text(m, "c"));
          const auto c = localize_candidate(text(m, "c"), find(id)->address);
          if (!c.empty()) {
            rtc.candidate_at = now_ms();
          }
          rtc.peer->candidate(c, text(m, "mid"));
        }
        return;
      }
    }
    if (type == "fb" || type == "idr" || type == "answer" || type == "ice" || type == "text" || type == "audio" || type == "video" || type == "cdraw") {
      return;  // 剛被換下來的觀看者還會送幾則，不算錯
    }
    invalid(id);
  }

  void controller_t::on_binary(int id, std::span<const uint8_t> data, via_e via) {
    auto *c = find(id);
    if (!c) {
      return;
    }
    heard_from(id, *c);
    if (c->role == role_e::none || !inputs.handle(id, data, via, now_ms())) {
      invalid(id);
    }
  }

  void controller_t::on_join(int id) {
    auto *c = find(id);
    if (c->role != role_e::none) {
      return;
    }
    if (remote_count() >= max_remotes) {
      end(id, "error", "too_many");
      return;
    }
    if (state == state_e::idle && now_ms() - idle_since > remote_grace_ms) {
      end(id, "error", "no_session");
      return;
    }
    c->role = role_e::remote;
    if (state != state_e::idle) {
      send(id, {{"t", "stage"}, {"s", stage}});
    }
    log::print(log::info, "[ws] remote control joined");
  }

  void controller_t::on_stop(int id, bool quit) {
    if (id != viewer) {
      end(id, "quit");  // 遙控器離開不影響正在看的人
      return;
    }
    log::print(log::info, "[session] viewer left, quit_app={}", quit);
    end(id, "quit");
    viewer_device.clear();
    restart = false;
    if (quit && state == state_e::idle) {
      return;
    }
    stop_session(quit);
  }

  bool controller_t::connected_with(std::string_view login) const {
    return std::any_of(conns.begin(), conns.end(), [&](const auto &c) {
      return c.second.device.login == login;
    });
  }

  void controller_t::drop_device(std::string_view device) {
    std::vector<int> ids;
    for (const auto &[id, c] : conns) {
      if (c.device.id == device) {
        ids.push_back(id);
      }
    }
    for (const int id : ids) {
      end(id, "revoked");
    }
    if (viewer_device == device) {
      viewer_device.clear();
      restart = false;
      stop_session(false);
    }
  }

  void controller_t::check_revoked() {
    std::vector<std::string> gone;
    for (const auto &[id, c] : conns) {
      if (!auth.exists(c.device.id)) {
        gone.push_back(c.device.id);
      }
    }
    if (!viewer_device.empty() && !auth.exists(viewer_device)) {
      gone.push_back(viewer_device);
    }
    for (const auto &id : gone) {
      log::print(log::info, "[auth] browser {}... is no longer paired; disconnecting", id.substr(0, 4));
      drop_device(id);
    }
  }

  // ── 場次 ─────────────────────────────────────────────────────────────────

  void controller_t::on_start(int id, const json &m) {
    const auto app = number(m, "app", 1, INT32_MAX);
    const auto w = number(m, "w", 320, 7680);
    const auto h = number(m, "h", 180, 4320);
    const auto rate_fps = number(m, "fps", 10, 240);
    const auto kbps = number(m, "kbps", 500, 50000);
    start_t s;
    if (const auto it = m.find("codecs"); it != m.end() && it->is_array()) {
      for (const auto &name : *it) {
        const auto c = name.is_string() ? codec_from_name(name.get<std::string>()) : std::nullopt;
        if (c && std::find(s.req.codecs.begin(), s.req.codecs.end(), *c) == s.req.codecs.end()) {
          s.req.codecs.push_back(*c);
        }
      }
    }
    if (!app || !w || !h || !rate_fps || !kbps || s.req.codecs.empty()) {
      end(id, "error", "bad_request");
      return;
    }
    s.req.app = *app;
    s.req.width = *w & ~1;  // 4:2:0 編碼要偶數
    s.req.height = *h & ~1;
    s.req.fps = *rate_fps;
    s.entry_kbps = *kbps;
    s.req.limit_kbps = std::max(*kbps, number(m, "direct", 500, 50000).value_or(0));
    s.req.takeover = flag(m, "takeover");
    s.req.client_cursor = flag(m, "clientCursor");  // §CLIENT-CURSOR：舊頁面沒帶欄位就是 false，整場照舊
    s.adaptive = flag(m, "auto", true);
    s.from_kbps = number(m, "from", 500, 50000).value_or(0);
    s.from_direct_kbps = number(m, "fromDirect", 500, 50000).value_or(0);
    s.req.motion = flag(m, "motion");
    const auto transport = text(m, "transport");
    s.transport = transport == "ws" ? transport_e::ws : transport == "rtc" ? transport_e::rtc : transport_e::auto_;

    auto *c = find(id);
    const auto device = c->device;
    if (state != state_e::idle && !viewer_device.empty() && viewer_device != device.id && !s.req.takeover) {
      end(id, "busy", {}, viewer_label);
      return;
    }
    if (viewer != 0 && viewer != id) {
      end(viewer, "replaced");
    } else if (viewer == id) {
      inputs.release(id);  // 前面按住的可能是從 WebRTC 送來的，那條馬上要關，放開的訊息到不了
      detach_viewer();
    }
    c = find(id);
    c->role = role_e::view;
    viewer = id;
    viewer_device = device.id;
    viewer_label = device.name;
    grace_until.reset();
    want = std::move(s);

    const bool live = state == state_e::starting || state == state_e::streaming;
    const auto &a = want.req;
    const auto &b = running.req;
    const bool same = live && a.app == b.app && a.width == b.width && a.height == b.height && a.fps == b.fps && a.motion == b.motion && a.limit_kbps <= b.limit_kbps &&
                      (state == state_e::streaming ? std::find(a.codecs.begin(), a.codecs.end(), codec) != a.codecs.end() : a.codecs == b.codecs);
    if (same) {
      log::print(log::info, "[session] viewer reattached");
      send(id, {{"t", "stage"}, {"s", stage}});
      if (state == state_e::streaming) {
        attach_viewer();
      }
      return;
    }
    if (state == state_e::idle) {
      begin_session();
      return;
    }
    restart = true;
    stage = "launching";
    send(id, {{"t", "stage"}, {"s", stage}});
    stop_session(false);
  }

  void controller_t::begin_session() {
    restart = false;
    cursor = cursor_e::unknown;
    local_cursor.reset();  // §CLIENT-CURSOR：新的一場，形狀編號從 1 重新來，上一場的快取不帶進來
    cursor_draw.reset();
    state = state_e::starting;
    early_frames.clear();  // 上一場或上一輪留下的影像不可以帶進這一場
    hold_timer();
    running = want;
    const auto now = now_ms();
    rate.start(running.entry_kbps, running.adaptive, now, running.from_kbps);
    running.req.start_kbps = rate.take_update(now).value_or(running.entry_kbps);
    stage = "launching";
    send(viewer, {{"t", "stage"}, {"s", stage}});
    log::print(
      log::info, "[session] start {}x{}@{}{} limit={} kbps direct={} kbps start={} kbps auto={} transport={}",
      running.req.width, running.req.height, running.req.fps, running.req.motion ? " motion" : "", running.entry_kbps, running.req.limit_kbps, running.req.start_kbps, running.adaptive,
      running.transport == transport_e::ws ? "ws" : running.transport == transport_e::rtc ? "rtc" : "auto"
    );

    const auto current = ++session;
    // 事件從別的執行緒來：轉到主執行緒，而且只收這一場的
    const auto on_main = [this, current](auto handler) {
      return [this, current, handler](auto... args) {
        net::post(io, [this, current, handler, ... args = std::move(args)]() mutable {
          if (session == current) {
            handler(std::move(args)...);
          }
        });
      };
    };
    stream_events_t ev;
    ev.stage = on_main([this](const char *s) {
      on_stage(s);
    });
    ev.format = on_main([this](codec_e c, int w, int h, int f) {
      on_format(c, w, h, f);
    });
    ev.video = on_main([this](video_frame_t f) {
      on_video(std::move(f));
    });
    ev.audio = on_main([this](shared_bytes_t p) {
      on_audio(std::move(p));
    });
    ev.rumble = on_main([this](uint8_t slot, uint16_t low, uint16_t high) {
      on_rumble(slot, low, high);
    });
    ev.cursor = on_main([this](cursor_e now) {
      on_cursor(now);
    });
    // §CLIENT-CURSOR 的回呼在 common-c 的接收執行緒：跟 ev.cursor 同一條 on_main 轉到主執行緒再組裝與送 JSON。
    ev.client_cursor_state = on_main([this](client_cursor_state_t now) {
      on_client_cursor_state(std::move(now));
    });
    ev.client_cursor_chunk = on_main([this](client_cursor_chunk_t chunk) {
      on_client_cursor_chunk(std::move(chunk));
    });
    ev.bitrate = on_main([this](int applied, int max, int f) {
      on_host_rate(applied, max, f);
    });
    ev.ended = on_main([this](const stream_end_t &e) {
      on_ended(e);
    });
    backend.start(running.req, std::move(ev));
  }

  void controller_t::stop_session(bool quit) {
    grace_until.reset();
    if (state == state_e::stopping && quit) {
      backend.stop(true);  // 正在停（換設定、寬限到期）時又按了「離開並結束」：補上要關掉程式這件事
      return;
    }
    if (state != state_e::starting && state != state_e::streaming) {
      return;
    }
    state = state_e::stopping;
    early_frames.clear();
    inputs.set_active(false);
    send_cursor_draw(false);  // §CLIENT-CURSOR：場次要收了，先請主機照畫（斷線時主機也會清，這裡先送是保險）
    backend.stop(quit);
  }

  void controller_t::on_stage(const char *s) {
    if (state == state_e::stopping) {
      return;
    }
    stage = s;
    send(viewer, {{"t", "stage"}, {"s", stage}});
    for (const auto &[id, c] : conns) {
      if (c.role == role_e::remote) {
        send(id, {{"t", "stage"}, {"s", stage}});
      }
    }
    if (std::string_view {s} != "streaming" || state == state_e::streaming) {
      return;
    }
    state = state_e::streaming;
    inputs.set_active(true);
    if (viewer != 0) {
      attach_viewer();
      // 串流開始前就已經到主機介面的關鍵幀：attach_viewer() 設好碼率與閘門後照原順序送出，不必再等下一張
      auto frames = early_frames.take();
      for (auto &f : frames) {
        on_video(std::move(f));
      }
    } else {
      early_frames.clear();
    }
  }

  void controller_t::on_format(codec_e c, int w, int h, int f) {
    codec = c;
    width = w;
    height = h;
    fps = host_fps = wanted_fps = f;
    // H.264 同樣的畫質要的位元約是 HEVC 的 1.5 倍（實測 1.4～1.6）；AV1 比 HEVC 省一點，照 HEVC 算
    frames.start(now_ms(), w, h, f, c == codec_e::h264 ? 1.5 : 1.0);
    codec_text.clear();
    log::print(log::info, "[session] video {} {}x{}@{}", codec_name(c), w, h, f);
  }

  void controller_t::on_ended(const stream_end_t &e) {
    log::print(log::info, "[session] ended, code={}", e.code);
    const bool wanted = state == state_e::stopping;
    state = state_e::idle;
    local_cursor.reset();  // §CLIENT-CURSOR：主機場次已結束（斷線時主機自己清旗標），閘道這邊的快取也清空
    cursor_draw.reset();
    idle_since = now_ms();
    ++session;
    release_timer();
    inputs.set_active(false);
    grace_until.reset();
    const auto now = now_ms();
    if (rtc.state != rtc_state_e::off) {
      rtc_drop(now, "session ended", false);
    }
    if (closing) {
      return;
    }
    if (viewer != 0 && (restart || wanted)) {
      begin_session();
      return;
    }
    if (viewer != 0) {
      end(viewer, e.code, e.message, e.owner);
    }
    viewer_device.clear();
    if (!wanted) {
      // 應用程式結束或主機收掉場次：遙控器沒有東西可控了。自己停的那種可能馬上又要開，交給計時器。
      std::vector<int> remotes;
      for (const auto &[id, c] : conns) {
        if (c.role == role_e::remote) {
          remotes.push_back(id);
        }
      }
      for (const int id : remotes) {
        end(id, e.code == "busy" ? "host" : e.code, e.message);
      }
    }
  }

  void controller_t::attach_viewer() {
    const auto now = now_ms();
    // 碼率從頭探。§REVIEW-1223 R2 M3：要帶上次的線路能力，begin_session() 算好的那個在這裡會被蓋掉；
    // 網路換過也不要緊，比平常的起點高的部分是確認沒有排隊才走過去
    rate.start(want.entry_kbps, want.adaptive, now, want.from_kbps);
    frames.settle(now);
    direct_memory.attach(now, viewer_device, find(viewer)->network, want.from_direct_kbps);
    running.entry_kbps = want.entry_kbps;
    direct_kbps = want.req.limit_kbps;
    apply_rate();
    running.adaptive = want.adaptive;
    running.transport = want.transport;
    clock.reset();
    gate = {};
    info_sent = false;
    ws_fallback = false;
    last_rtt = 0;
    min_rtt = 0;
    if (auto *c = find(viewer)) {
      c->link->set_video_window(rate.current_kbps(), min_rtt);
    }
    sent_bytes = 0;
    sent_frames = 0;
    last_host_frame = 0;
    rtc_reset();
    if (want.transport != transport_e::ws) {
      rtc_begin(now);
    }
    send_cursor();  // 重新連上的頁面不知道斷線期間變成怎樣
    // §CLIENT-CURSOR：重新連上要重送形狀（同一場同一個 id 只送給這一頁一次），形狀送完才送引用它的最新狀態
    // 頁面先從頭來：斷開時已請主機照畫，而且主機場次可能重開過、形狀編號從 1 重來
    if (running.req.client_cursor) {
      send(viewer, {{"t", "creset"}}, control_e::must);
    }
    const auto shapes = local_cursor.attach();
    for (const auto &shape : shapes) {
      send_cursor_shape(shape);
    }
    if (const auto &latest = local_cursor.latest_state()) {
      if (const auto forward = local_cursor.on_state(*latest)) {
        send_client_cursor_state(*forward);
      }
    }
    key_since.reset();  // 上一場或上一個人沒等到的不算
    if (early_frames.empty()) {
      ask_key(now);  // 已經留住 stage streaming 前到的關鍵幀時不用再要一張
    }
  }

  void controller_t::detach_viewer() {
    if (rtc.state == rtc_state_e::active) {
      leave_direct(now_ms());
    }
    // §CLIENT-CURSOR：頁面斷線、被換下或被接手時，這一頁的本機指標已經不在了，主機要立刻照畫。
    // 不等下一頁換好指標（那要先收到形狀、decode 完）；同一個值上一圈已經送過也照送一次，送重複的
    // 0x5517 只是主機那邊再設一次相同的旗標，沒有副作用。
    const bool had_viewer = viewer != 0;
    viewer = 0;
    local_cursor.detach();
    if (had_viewer && state != state_e::idle) {
      cursor_draw.reset();
      send_cursor_draw(false);
    }
    early_frames.clear();
    rtc_reset();
    info_sent = false;
    key_wanted = false;
  }

  void controller_t::leave_direct(uint64_t now) {
    direct_memory.on_leave(now, rate.worth_keeping());
    if (now - rtc.summary_at >= rtc_summary_min_ms) {
      rtc_summary(now);
    }
  }

  // ── 影音 ─────────────────────────────────────────────────────────────────

  void controller_t::ask_key(uint64_t now) {
    if (state != state_e::streaming) {
      return;
    }
    key_wanted = true;
    if (!key_since) {
      key_since = now;
    }
    if (key_asked && now - *key_asked < key_interval_ms) {
      return;  // tick 會補送
    }
    key_asked = now;
    backend.request_idr();
  }

  void controller_t::send_video_info() {
    info_sent = true;
    send(viewer, {{"t", "video"}, {"codec", codec_text}, {"w", width}, {"h", height}, {"fps", host_fps}, {"via", ws_video_wanted() ? "ws" : "rtc"}}, control_e::must);
  }

  bool controller_t::ws_video_wanted() const {
    return rtc.state != rtc_state_e::active && (running.transport != transport_e::rtc || ws_fallback);
  }

  void controller_t::on_video(video_frame_t f) {
    // stage streaming 之前到的關鍵幀：先留住，等 on_stage() 接上 viewer；否則第一張 IDR 會被丟掉、要再等一張
    if (state == state_e::starting) {
      if (viewer != 0) {
        early_frames.offer(std::move(f));
      }
      return;
    }
    const std::span<const uint8_t> bits {f.packet->data() + video_header_size, f.packet->size() - video_header_size};
    if (f.key) {
      key_wanted = false;
      if (key_since) {
        // §REVIEW-1224 P10-8：看得出主機多久才照做（畫面不動時最容易慢）。掉包時會一直要，最多 10 秒一行
        const auto now = now_ms();
        if (now - key_logged >= 10000) {
          key_logged = now;
          log::print(log::info, "[session] key frame {} ms after asking", now - *key_since);
        }
        key_since.reset();
      }
      const auto text = codec_string(codec, bits);
      if (text != codec_text) {
        codec_text = text;
        info_sent = false;
      }
    }
    if (viewer == 0 || state != state_e::streaming) {
      return;
    }
    auto *c = find(viewer);
    const auto now = now_ms();
    last_host_frame = f.number;

    if (rtc.state == rtc_state_e::wait_key && f.key) {
      rtc.state = rtc_state_e::probing;
      rtc.since = now;
    }
    bool sent = false;
    // 影像 DataChannel（相容頁）：同一份訊息切換期兩邊都送、頁面證實後只送 DataChannel。
    // 碼率的時鐘照 WebSocket 那個走（頁面的 fb 帶同一顆 sendMs）：DataChannel 的量不進 RTP 的報告與時鐘
    const bool dc_video = rtc.audio_only && rtc.video_dc && rtc.peer && rtc.video_route.dc();
    bool stamped = false;
    const auto stamp_packet = [&]() {
      if (stamped) {
        return;
      }
      stamped = true;
      auto *p = f.packet->data();
      const auto stamp = static_cast<uint32_t>(now);
      p[0] = 1;
      p[1] = f.key ? 1 : 0;
      p[2] = p[3] = 0;
      put_u32(p + 4, f.number);
      put_u32(p + 8, static_cast<uint32_t>(f.pts_us));
      put_u32(p + 12, stamp);
      clock.on_sent(stamp, now, f.packet->size());
    };
    if (ws_video_wanted() && (!rtc.video_dc || !rtc.video_route.active() || rtc.video_route.ws())) {
      const auto backlog = std::max(c->link->video_backlog_ms(now), rate.queue_delay_ms());
      const auto verdict = gate.on_frame(now, f.key, backlog);
      if (verdict.request_idr) {
        ask_key(now);
      }
      if (verdict.send) {
        if (!info_sent) {
          if (codec_text.empty()) {
            return;  // 還沒看過關鍵幀，不知道怎麼設定解碼器；gate 也不會走到這裡
          }
          send_video_info();
        }
        stamp_packet();
        if (c->link->send_video(f.packet, f.key)) {
          // 佇列上限丟掉的畫面讓後面接不上，主動要關鍵幀並擋到它來，不等客戶端自己發現
          gate.require_key();
          ask_key(now);
        }
        sent = true;
      }
    }
    if (dc_video) {
      if (!info_sent && !codec_text.empty()) {
        send_video_info();
      }
      stamp_packet();
      if (rtc.peer->send_video_dc(*f.packet, f.number, f.key)) {
        sent = true;
      } else if (rtc.peer->video_dc_open() && now - rtc.video_drop_logged >= 10000) {
        // 積太多停送新幀：記一筆就好，降碼交給既有自動碼率（頁面回報的排隊延遲）
        rtc.video_drop_logged = now;
        log::print(log::info, "[rtc] video dc frame stopped (buffered {} bytes)", rtc.peer->video_dc_buffered());
      }
    }
    if (rtc.state == rtc_state_e::probing || rtc.state == rtc_state_e::active) {
      if (!info_sent) {
        send_video_info();  // 指定 WebRTC 時前面沒送過；前端收到這個才開始回報
      }
      // 瀏覽器只給解好的畫面，附在位元流裡的向量它看不到：拆下來另外送，用 RTP 時間對回那一張。
      // 新的瀏覽器在 answer 說轉換器讀得到（motion.in_video），就整段位元流跟著 RTP 走，不再另外送向量。
      const bool in_video = rtc.motion.in_video(running.req.motion);
      if (running.req.motion && !in_video) {
        // 瀏覽器要求補送影像封包就是真的有掉包：向量那條通道不重送，第二份也要開始送
        const auto nacks = rtc.peer->counts().nacks;
        if (nacks > rtc.motion_nacks) {
          rtc.motion_dup.on_loss(now);
        }
        rtc.motion_nacks = nacks;
      }
      bool pass = true;
      if (rtc.state == rtc_state_e::active) {
        const auto verdict = gate.on_frame(now, f.key, rtc_backlog(now));
        if (verdict.request_idr) {
          ask_key(now);
        }
        pass = verdict.send;
      }
      const auto payload = rtp_video_payload(codec, bits, running.req.motion, in_video);
      bytes_t m;
      if (pass && running.req.motion && !in_video && payload.size() < bits.size()) {
        m.resize(motion_header_size);
        m[0] = 3;
        put_u32(m.data() + 4, f.number);
        put_u32(m.data() + 8, rtc_peer_t::rtp_time(f.pts_us));
        m.insert(m.end(), bits.begin() + static_cast<std::ptrdiff_t>(payload.size()), bits.end());
        rtc.peer->send_motion(m);
      }
      // payload 是實際送上 RTP 的位元流（含向量時就是完整大小）；pacer、clock、gate 與 sent_bytes 都算進向量，
      // 不可以把向量當成免費的資料，不然實際碼率會超出上限。
      if (const auto seq = pass ? rtc.peer->send_video(payload, f.pts_us) : std::nullopt) {
        if (!m.empty()) {
          // 這條通道不重送，掉了那一張就補不出來；平常只送一份，最近真的有掉包才多送一份，隔著影像送
          const bool duplicate = rtc.motion_dup.needed();
          if (!rtc.motion_dup_logged) {
            rtc.motion_dup_logged = duplicate;
          } else if (*rtc.motion_dup_logged != duplicate) {
            rtc.motion_dup_logged = duplicate;
            log::print(log::info, "[rtc] motion {} ({})", duplicate ? "sent twice" : "sent once", duplicate ? "recent loss" : "no recent loss");
          }
          if (duplicate) {
            rtc.peer->send_motion(m);
          }
        }
        if (f.key && !rtc.key_seq) {
          rtc.key_seq = seq;
        }
        const auto stamp = static_cast<uint32_t>(now);
        ++rtc.sent_frames;
        rtc.clock.on_sent(stamp, now, bits.size());
        rtc.frames.emplace_back(*seq, stamp);
        if (rtc.frames.size() > 1024) {
          rtc.frames.pop_front();
        }
        sent = true;
      }
    }
    if (sent) {
      sent_bytes += bits.size();
      ++sent_frames;
    }
  }

  void controller_t::on_audio(shared_bytes_t packet) {
    auto *c = find(viewer);
    if (!c || state != state_e::streaming) {
      return;
    }
    if (c->plain_audio && converter && *converter) {
      packet = converter->convert(*packet);
      if (!packet) {
        return;  // 頁面看序號補空檔
      }
    }
    sent_bytes += packet->size();
    // 聲音照序號去重，切換期間兩條都送也不會重複播；只送一條的話切換那一刻會斷一下
    if (rtc.state == rtc_state_e::active) {
      rtc.peer->send_audio(*packet);
    } else if (rtc.audio_only && rtc.peer && rtc.state != rtc_state_e::off) {
      if (rtc.audio_route.ws()) {
        c->link->send_audio(packet);
      }
      if (rtc.audio_route.dc()) {
        rtc.peer->send_audio(*packet);
      }
    } else {
      c->link->send_audio(std::move(packet));
    }
  }

  void controller_t::on_rumble(uint8_t slot, uint16_t low, uint16_t high) {
    if (const auto owner = inputs.pad_owner(slot)) {
      // §REVIEW-1223 R2 L3：線路停住時只留最新的，舊的強度晚到也沒有用，還會把別的訊息擠掉
      send(owner->conn, {{"t", "rumble"}, {"pad", owner->pad}, {"lo", low}, {"hi", high}}, control_e::normal, 1 + owner->pad);
    }
  }

  void controller_t::on_cursor(cursor_e now) {
    cursor = now;
    if (viewer != 0 && state == state_e::streaming) {
      send_cursor();
    }
  }

  void controller_t::send_cursor() {
    send(viewer, {{"t", "cursor"}, {"s", cursor == cursor_e::hidden ? "hidden" : cursor == cursor_e::shown ? "shown" : "unknown"}});
  }

  // §CLIENT-CURSOR：以下都在主執行緒（回呼由 begin_session 的 on_main 轉過來）。
  // 形狀與狀態先進 local_cursor 組裝與決定要不要送，真的要送才變成 JSON：
  // cshape 用 must（同一個 id 送丟了這一場不會再送，頁面就永遠缺那張形狀），大小有形狀上限
  // （128x128x4 的 RGBA base64 約 87 KB），跟一般控制訊息一樣走 control queue；
  // cstate 只在 (狀態, 編號, 主機螢幕大小) 變了才送（主機的位置重送在這裡被擋下），
  // 還沒送出的同一種只留最新的一則。
  void controller_t::on_client_cursor_state(client_cursor_state_t now) {
    if (const auto forward = local_cursor.on_state(now); forward && viewer != 0 && state == state_e::streaming) {
      send_client_cursor_state(*forward);
    }
  }

  void controller_t::on_client_cursor_chunk(client_cursor_chunk_t chunk) {
    if (const auto shape = local_cursor.on_chunk(chunk); shape && viewer != 0 && state == state_e::streaming) {
      send_cursor_shape(*shape);
    }
  }

  void controller_t::send_cursor_shape(const client_cursor_shape_t &shape) {
    send(viewer,
         {{"t", "cshape"},
          {"id", shape.id},
          {"w", shape.w},
          {"h", shape.h},
          {"hx", shape.hx},
          {"hy", shape.hy},
          {"rgba", base64_encode(bgra_to_rgba(shape.bgra))}},
         control_e::must);
  }

  void controller_t::send_client_cursor_state(const client_cursor_state_t &now) {
    send(viewer, {{"t", "cstate"}, {"s", client_cursor_name(now.state)}, {"id", now.id}, {"dw", now.display_w}, {"dh", now.display_h}}, control_e::normal, 1000);
  }

  void controller_t::send_cursor_draw(bool client_draws) {
    if (const auto value = cursor_draw.want(client_draws)) {
      backend.client_cursor_draw(*value);
    }
  }

  void controller_t::on_host_rate(int applied_kbps, int max_kbps, int f) {
    rate.on_host_rate(applied_kbps, max_kbps);
    if (applied_kbps < 0) {
      return;  // 沒有成功：碼率那邊會再要求一次，張數跟著一起送
    }
    if (f <= 0) {
      frames.disable();  // 舊的主機：不能中途改
      wanted_fps = fps;
    } else if (f != host_fps) {
      log::print(log::info, "[rate] {} -> {} fps ({} kbps)", host_fps, f, rate.current_kbps());
      host_fps = f;
      if (viewer != 0) {
        send(viewer, {{"t", "fps"}, {"v", host_fps}}, control_e::must);
      }
    }
  }

  void controller_t::adjust_frames(uint64_t now) {
    // 碼率固定的話，碼率與張數都是使用者自己選的。補幀的場次主機本來就只送一半，再少就補不好
    const int want = running.adaptive && !running.req.motion ? frames.update(now, rate.current_kbps(), rate.limit_kbps(), rate.climbing()) : frames.reset();
    if (want != wanted_fps && want > 0 && wanted_kbps > 0) {
      wanted_fps = want;
      backend.set_bitrate(wanted_kbps, wanted_fps);
    }
  }

  void controller_t::apply_rate() {
    if (const auto kbps = rate.take_update(now_ms())) {
      wanted_kbps = *kbps;
      backend.set_bitrate(*kbps, wanted_fps);
      if (rtc.peer) {
        rtc.peer->set_rate(*kbps);
      }
      if (auto *c = find(viewer)) {
        c->link->set_video_window(*kbps, min_rtt);
      }
      log::print(log::debug, "[rate] {} kbps", *kbps);
    }
  }

  void controller_t::on_feedback(const json &m) {
    if (state != state_e::streaming) {
      return;
    }
    const auto now = now_ms();
    last_rtt = number(m, "rtt", 0, 60000).value_or(last_rtt);
    if (last_rtt > 0 && (min_rtt == 0 || last_rtt < min_rtt)) {
      min_rtt = last_rtt;
    }
    if (auto *c = find(viewer)) {
      c->link->set_video_window(rate.current_kbps(), min_rtt);
    }
    const int decoded = number(m, "dec", 0, INT32_MAX).value_or(0);
    const auto source = text(m, "via");

    if (rtc.state == rtc_state_e::probing) {
      // 前端有講畫面從哪裡來就聽它的；沒講的話退而求其次，看接收報告有沒有收完那張關鍵幀
      if (source == "rtc" || (source.empty() && rtc.key_received)) {
        rtc_activate(now);
      }
    }
    if (rtc.state == rtc_state_e::active) {
      // 碼率跟著接收報告走（on_rtc_report），這裡只看有沒有解出畫面。前端的來回時間兩三秒才更新一次，拿來判斷塞車會慢半拍，
      // 已經不塞了又會繼續降。
      rtc.health.on_feedback(now, decoded, rtc.sent_frames, flag(m, "hid"));
      return;
    }
    feedback_t fb;
    fb.now = now;
    if (const auto at = m.find("at"); at != m.end() && at->is_number_unsigned() && at->get<uint64_t>() <= UINT32_MAX) {
      const auto ack = clock.acknowledge(static_cast<uint32_t>(at->get<uint64_t>()), now);
      fb.delay_ms = ack.delay_ms;
      fb.delivered_kbps = ack.delivered_kbps;
      fb.offered_kbps = ack.offered_kbps;
      fb.advanced = ack.advanced;
      fb.flowing = ack.flowing;
      fb.drained = ack.drained;
    }
    adjust_rate(fb);
  }

  void controller_t::adjust_rate(const feedback_t &fb) {
    const int before = rate.current_kbps();
    rate.on_feedback(fb);
    if (const int after = rate.current_kbps(); after < before) {
      if (rate.backed_off_at(fb.now)) {
        direct_memory.on_lowered(fb.now);
      }
      log::print(log::info, "[rate] {} -> {} kbps (queue {} ms, loss {} per mille, delivered {} kbps)", before, after, rate.queue_delay_ms(), fb.loss_permille, fb.delivered_kbps.value_or(-1));
    }
    apply_rate();
  }

  void controller_t::on_rtc_report(const rtc_report_t &r) {
    const auto highest_seq = r.highest_seq;
    if (rtc.key_seq && static_cast<int16_t>(highest_seq - *rtc.key_seq) >= 0) {
      rtc.key_received = true;
    }
    if (rtc.state != rtc_state_e::active) {
      return;
    }
    const auto now = now_ms();
    feedback_t fb;
    fb.now = now;
    rtc.motion_dup.on_report(now, highest_seq, r.cumulative_lost);
    rtc.summary.on_report(highest_seq, r.cumulative_lost, r.jitter, r.rtt_ms);
    fb.loss_permille = rtc.loss.on_report(now, highest_seq, r.cumulative_lost);
    const bool heavy_loss = fb.loss_permille > rate_controller_t::loss_limit_permille;
    rtc.health.on_report(now, highest_seq, heavy_loss);
    // 最後一個整張都到了的
    const auto it = std::find_if(rtc.frames.rbegin(), rtc.frames.rend(), [&](const auto &f) {
      return static_cast<int16_t>(highest_seq - f.first) >= 0;
    });
    if (it == rtc.frames.rend()) {
      return;
    }
    const auto ack = rtc.clock.acknowledge(it->second, now);
    // 沒有新的封包到：「現在減送出時間」只會一直變大，不代表排隊變長。最後幾個封包被丟掉時它永遠不會前進，
    // 拿它當排隊延遲的話，停送之後就再也不會恢復。線路真的斷了由 rtc.health 判斷。
    if (ack.advanced || ack.drained) {
      fb.delay_ms = ack.delay_ms;
      fb.delivered_kbps = ack.delivered_kbps;
      fb.offered_kbps = ack.offered_kbps;
      fb.advanced = ack.advanced;
      fb.flowing = ack.flowing;
      fb.drained = ack.drained;
      adjust_rate(fb);
      rtc.queue = rate.queue_delay_ms();
      rtc.queue_at = now;
    } else if (heavy_loss) {
      adjust_rate(fb);
    }
  }

  int64_t controller_t::rtc_backlog(uint64_t now) {
    // 停送期間塞住的資料會照時間消化掉。不能等接收報告說清空：最後一段被丟掉的話，它不會再前進。
    if (gate.dropping()) {
      rtc.queue = std::max<int64_t>(rtc.queue - static_cast<int64_t>(now - rtc.queue_at), 0);
    }
    rtc.queue_at = now;
    return rtc.queue;
  }

  // ── WebRTC ───────────────────────────────────────────────────────────────

  void controller_t::rtc_reset() {
    const auto generation = rtc.generation + 1;
    rtc = {};
    rtc.generation = generation;
  }

  void controller_t::rtc_begin(uint64_t now) {
    const auto retry = rtc.retry;
    const bool data_only = rtc.data_only;
    rtc_reset();
    inputs.channel_reset(viewer);
    const auto generation = rtc.generation;
    rtc.retry = retry;
    rtc.data_only = data_only;
    rtc.since = now;
    rtc.state = rtc_state_e::connecting;
    const auto on_main = [this, generation](auto handler) {
      return [this, generation, handler](auto... args) {
        net::post(io, [this, generation, handler, ... args = std::move(args)]() mutable {
          if (rtc.generation == generation && rtc.peer) {
            handler(std::move(args)...);
          }
        });
      };
    };
    rtc_events_t ev;
    ev.offer = on_main([this](std::string sdp) {
      send(viewer, {{"t", "offer"}, {"sdp", sdp}});
    });
    ev.candidate = on_main([this](std::string c, std::string mid) {
      count_kind(rtc.own_kinds, c);
      if (!c.empty()) {
        rtc.candidate_at = now_ms();
      }
      send(viewer, {{"t", "ice"}, {"c", c}, {"mid", mid}});
    });
    ev.path = on_main([this] {
      rtc.path = true;
    });
    ev.connected = on_main([this] {
      if (rtc.state == rtc_state_e::connecting) {
        rtc.since = now_ms();
        if (rtc.audio_only) {
          rtc.state = rtc_state_e::audio_only;
          rtc.counted_video = rtc.peer->video_dc_counts();
          rtc.summary_at = rtc.since;
          log::print(log::info, "[rtc] connected (audio only)");
        } else {
          rtc.state = rtc_state_e::wait_key;
          log::print(log::info, "[rtc] connected");
          ask_key(rtc.since);
        }
      }
    });
    ev.failed = on_main([this] {
      rtc_drop(now_ms(), "disconnected", true);
    });
    ev.input = on_main([this](bytes_t b) {
      on_binary(viewer, b, via_e::rtc);
    });
    ev.key_request = on_main([this] {
      ask_key(now_ms());
    });
    ev.report = on_main([this](rtc_report_t r) {
      on_rtc_report(r);
    });
    if (!rtc_config.stun.empty()) {
      std::rotate(rtc_config.stun.begin(), rtc_config.stun.begin() + 1, rtc_config.stun.end());
    }
    try {
      rtc.peer = std::make_unique<rtc_peer_t>(rtc_config, codec, std::move(ev), data_only);
      rtc.peer->set_rate(rate.current_kbps());
    } catch (const std::exception &e) {
      log::print(log::warning, "[rtc] cannot start: {}", e.what());
      rtc.gave_up = true;
      rtc_drop(now, "setup failed", false);
    }
  }

  void controller_t::rtc_activate(uint64_t now) {
    rtc.state = rtc_state_e::active;
    rtc.since = now;
    rtc.health.start(now, rtc.sent_frames);
    rtc.loss.reset();
    rtc.queue = 0;
    gate.open();  // WebRTC 這條已經從關鍵幀開始送了
    rtc.retry.on_active(now);
    rtc.counted = rtc.peer->counts();
    rtc.summary_at = now;
    rate.on_transport_change(now);
    rate.set_limit(direct_kbps);
    direct_memory.on_enter(now);
    if (direct_memory.kbps() > 0) {
      // §REVIEW-1224 P10-6：直連的上限是入口的兩倍以上，照一般的步伐要半分鐘才到，而且每次重連都要再等一次
      rate.recall(direct_memory.kbps());
    }
    send_video_info();
    log::print(log::info, "[rtc] video now goes over WebRTC ({} kbps, limit {}, remembered {})", rate.current_kbps(), direct_kbps, direct_memory.kbps());
  }

  void controller_t::rtc_summary(uint64_t now) {
    const auto c = rtc.peer->counts();
    const auto s = rtc.summary.take();
    log::print(log::info, "[rtc] last {} s: sent={} loss={} nack={} resent={} rtt={} jitter={} rate={} path={}", (now - rtc.summary_at + 500) / 1000, c.sent - rtc.counted.sent, s.rtt_ms < 0 ? -1 : static_cast<int>(s.loss_permille), c.nacks - rtc.counted.nacks, c.resent - rtc.counted.resent, s.rtt_ms, s.jitter_ms, rate.current_kbps(), rtc.peer->path());
    rtc.counted = c;
    rtc.summary_at = now;
  }

  void controller_t::rtc_video_summary(uint64_t now) {
    if (!rtc.peer) {
      return;
    }
    const auto c = rtc.peer->video_dc_counts();
    const auto &d = rtc.counted_video;
    const char *via = rtc.video_route.route() == video_route_e::dc ? "dc" : rtc.video_route.dc() ? "both" : "ws";
    log::print(
      log::info, "[rtc] video dc {} s: frames={} pkts={} resent={} dropped={} missing={} buffered={} via={}",
      (now - rtc.summary_at + 500) / 1000, c.frames - d.frames, c.packets - d.packets, c.resent - d.resent, c.dropped - d.dropped,
      c.missing - d.missing, rtc.peer->video_dc_buffered(), via);
    rtc.counted_video = c;
    rtc.summary_at = now;
  }

  void controller_t::rtc_drop(uint64_t now, const char *reason, bool retry) {
    if (rtc.state == rtc_state_e::off) {
      return;
    }
    const bool was_active = rtc.state == rtc_state_e::active;
    if (was_active) {
      leave_direct(now);
    }
    const bool never_connected = rtc.state == rtc_state_e::connecting && !rtc.audio_only;
    if (rtc.state != rtc_state_e::connecting && !rtc.audio_only && viewer != 0) {
      // 按住的東西可能是從 DataChannel 送來的，放開的訊息還卡在裡面、永遠到不了：不放開的話角色會一直往前走。
      // 只送聲音的連線不送輸入，放開反而會打斷使用者正按著的
      inputs.release(viewer);
    }
    inputs.channel_reset(viewer);
    log::print(log::info, "[rtc] closed: {}", reason);
    if (never_connected && rtc.answered_at && !rtc.path) {
      // 不含位址。瀏覽器有兩個 srflx＝它那邊的 NAT 對不同的目的地用不同的對外埠，打洞本來就不一定會中
      log::print(log::info, "[rtc] candidates: host {}, browser {}", kinds_text(rtc.own_kinds), kinds_text(rtc.their_kinds));
    }
    if (viewer != 0) {
      send(viewer, {{"t", "rtcoff"}}, control_e::must);
    }
    if (rtc.state == rtc_state_e::audio_only && rtc.video_dc && rtc.peer && now - rtc.summary_at >= rtc_summary_min_ms) {
      rtc_video_summary(now);
    }
    rtc.peer.reset();
    ++rtc.generation;
    rtc.state = rtc_state_e::off;
    rtc.audio_only = false;
    rtc.audio_route.stop();
    rtc.video_dc = false;
    rtc.video_route.stop();
    rtc.motion.reset();
    rtc.key_seq.reset();
    rtc.key_received = false;
    rtc.clock.reset();
    rtc.frames.clear();
    if (retry && !rtc.gave_up && viewer != 0) {
      rtc.retry_at = now + rtc.retry.on_dropped(now, never_connected);
    }
    if (viewer == 0 || state != state_e::streaming) {
      return;
    }
    if (was_active || (running.transport == transport_e::rtc && !ws_fallback)) {
      ws_fallback = true;
      rate.on_transport_change(now);
      rate.set_limit(running.entry_kbps);
      if (was_active) {
        rate.recall(0);  // 還沒爬到的那個目標是直連的
      }
      if (auto *c = find(viewer)) {
        c->link->set_video_window(rate.current_kbps(), min_rtt);
      }
      clock.reset();
      gate.require_key();
      info_sent = false;  // 關鍵幀來時再送一次 video（via ws），前端靠它切回去
      ask_key(now);
    }
  }

  void controller_t::rtc_tick(uint64_t now) {
    switch (rtc.state) {
      case rtc_state_e::off:
        if (rtc.retry_at && now >= *rtc.retry_at && state == state_e::streaming) {
          rtc_begin(now);
        }
        break;
      case rtc_state_e::connecting:
        if (running.transport == transport_e::rtc && !ws_fallback && now - rtc.since > rtc_only_ms) {
          ws_fallback = true;
          gate.require_key();
          ask_key(now);
        }
        if (rtc.answered_at && !rtc.path && rtc_path_expired(now, *rtc.answered_at, rtc.candidate_at)) {
          rtc_drop(now, "no way through to the browser", true);
        } else if (now - rtc.since > rtc_connect_ms) {
          rtc_drop(now, "connection timed out", true);
        }
        break;
      case rtc_state_e::audio_only:
        if (rtc.video_dc && rtc.peer && now - rtc.summary_at >= rtc_summary_ms) {
          rtc_video_summary(now);
        }
        break;
      case rtc_state_e::wait_key:
        if (now - rtc.since > rtc_probe_ms) {
          rtc_drop(now, "no key frame", true);
        }
        break;
      case rtc_state_e::probing:
        if (now - rtc.since > rtc_probe_ms) {
          rtc_drop(now, rtc.key_received ? "the browser did not show the video" : "video did not arrive", true);
        }
        break;
      case rtc_state_e::active:
        switch (rtc.health.check(now)) {
          case rtc_health_t::verdict_e::ok:
            if (now - rtc.summary_at >= rtc_summary_ms) {
              rtc_summary(now);
            }
            break;
          case rtc_health_t::verdict_e::lost:
            rtc_drop(now, "video stopped arriving", true);
            break;
          case rtc_health_t::verdict_e::undecodable:
            rtc.gave_up = true;  // 封包都有到卻解不出來：WebSocket 那條的解碼器才是好的
            rtc_drop(now, "the browser stopped decoding", false);
            break;
        }
        break;
    }
  }

  // ── 計時 ─────────────────────────────────────────────────────────────────

  void controller_t::tick() {
    timer.expires_after(std::chrono::milliseconds {tick_ms});
    timer.async_wait([this](boost::system::error_code ec) {
      if (!ec) {
        tick();
      }
    });
    if (closing) {
      return;
    }
    const auto now = now_ms();
    if (grace_until && now >= *grace_until) {
      log::print(log::info, "[session] viewer did not come back; stopping");
      viewer_device.clear();
      stop_session(false);
    }
    if (viewer != 0 && state == state_e::streaming) {
      if (key_wanted) {
        ask_key(now);
      }
      rtc_tick(now);
      adjust_frames(now);
    }
    std::vector<int> silent;
    std::vector<int> orphans;
    for (auto &[id, c] : conns) {
      if (c.role != role_e::none && !c.muted && now - c.heard > input_silence_ms) {
        c.muted = true;
        inputs.release(id);
        if (id == viewer) {
          log::print(log::info, "[session] nothing from the viewer for {} s (video via {}, {} ms waiting to be sent)", input_silence_ms / 1000, rtc.state == rtc_state_e::active ? "rtc" : "ws", c.link->video_backlog_ms(now));
        }
      }
      if (c.role == role_e::none && now - c.since > role_timeout_ms) {
        silent.push_back(id);
      } else if (c.role == role_e::remote && state == state_e::idle && now - idle_since > remote_grace_ms) {
        orphans.push_back(id);
      }
    }
    for (const int id : silent) {
      end(id, "error", "timeout");
    }
    for (const int id : orphans) {
      end(id, "host", "no_session");
    }
    if (now - second_at >= 1000) {
      every_second(now);
    }
    if (now - revoke_at >= 5000) {
      revoke_at = now;
      check_revoked();
    }
  }

  void controller_t::every_second(uint64_t now) {
    const auto elapsed = std::max<uint64_t>(now - second_at, 1);
    second_at = now;
    if (viewer != 0 && state == state_e::streaming) {
      direct_memory.seen(now);
      json m {
        {"t", "stats"},
        {"kbps", sent_bytes * 8 / elapsed},
        {"rate", rate.current_kbps()},
        {"keep", rate.worth_keeping()},
        {"fps", static_cast<int>(std::lround(sent_frames * 1000.0 / static_cast<double>(elapsed)))},
        {"via", rtc.state == rtc_state_e::active ? "rtc" : "ws"},
        {"rtt", last_rtt},
        {"remotes", remote_count()},
      };
      if (rtc.video_dc) {
        m["vf"] = last_host_frame;  // 頁面拿它跟 DataChannel 收齊的幀號比：主機有新幀、通道沒有，才算壞了
      }
      send(viewer, m);
    }
    sent_bytes = 0;
    sent_frames = 0;
  }

  void controller_t::shutdown() {
    if (closing) {
      return;
    }
    closing = true;
    while (!conns.empty()) {
      end(conns.begin()->first, "host");
    }
    restart = false;
    stop_session(false);
    release_timer();
    timer.cancel();
  }

  void controller_t::hold_timer() {
    if (timer_held) {
      return;
    }
    timer_held = true;
    if (timer_resolution) {
      timer_resolution->acquire();
    }
  }

  void controller_t::release_timer() {
    if (!timer_held) {
      return;
    }
    timer_held = false;
    if (timer_resolution) {
      timer_resolution->release();
    }
  }
}  // namespace gw
