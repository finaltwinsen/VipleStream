/**
 * @file moonlight_session.cpp
 */
#include "moonlight_session.h"

#include "log.h"
#include "rate_control.h"

#include <Limelight.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <utility>

namespace gw {
  namespace {
    constexpr int packet_size = 1392;

    std::atomic<moonlight_session_t *> current {nullptr};

    int video_format(codec_e c) {
      switch (c) {
        case codec_e::h264:
          return VIDEO_FORMAT_H264;
        case codec_e::hevc:
          return VIDEO_FORMAT_H265;
        default:
          return VIDEO_FORMAT_AV1_MAIN8;
      }
    }

    bool host_encodes(int support, codec_e c) {
      switch (c) {
        case codec_e::h264:
          return support & SCM_H264;
        case codec_e::hevc:
          return support & SCM_HEVC;
        default:
          return support & SCM_AV1_MAIN8;
      }
    }

    cursor_e cursor_from(int li_state) {
      switch (li_state) {
        case LI_CURSOR_STATE_SHOWN:
          return cursor_e::shown;
        case LI_CURSOR_STATE_HIDDEN:
          return cursor_e::hidden;
        default:
          return cursor_e::unknown;
      }
    }

    client_cursor_e client_cursor_from(int cc_state) {
      switch (cc_state) {
        case VIPLE_CC_STATE_FREE:
          return client_cursor_e::free;
        case VIPLE_CC_STATE_HIDDEN:
          return client_cursor_e::hidden;
        case VIPLE_CC_STATE_CAPTURED:
          return client_cursor_e::captured;
        default:
          return client_cursor_e::unknown;
      }
    }

    void silent_log(const char *, ...) {
      // common-c 的訊息量很大，而且含位址；要緊的（階段失敗、結束碼）這裡自己記
    }
  }  // namespace

  struct moonlight_session_t::callbacks_t {
    static void stage_starting(int) {
      // LiStartConnection 一開始會把中斷旗標清掉，太早送的中斷會被吃掉，所以每個階段再看一次
      if (auto *s = current.load()) {
        std::lock_guard lock {s->control};
        if (s->stop_requested) {
          LiInterruptConnection();
        }
      }
    }

    static void stage_failed(int stage, int error) {
      log::print(log::warning, "[stream] stage failed: {} (error {})", LiGetStageName(stage), error);
    }

    static void terminated(int code) {
      if (auto *s = current.load()) {
        // 不可以在這裡呼叫 LiStopConnection（會等自己結束），交給場次執行緒
        std::lock_guard lock {s->control};
        s->terminated = true;
        s->terminate_code = code;
        s->wake.notify_all();
      }
    }

    // §CLIENT-CURSOR：在 common-c 的控制接收執行緒上呼叫。只複製資料就交出去（轉到主執行緒是 controller 的 on_main），
    // chunk 的 data 只在這段時間有效，所以這裡一定要複製完。
    static void client_cursor(const VipleCcState *state, const VipleCcShapeChunk *chunk) {
      auto *s = current.load();
      if (!s) {
        return;
      }
      if (state) {
        if (s->events.client_cursor_state) {
          s->events.client_cursor_state({client_cursor_from(state->state), state->shapeId, state->displayWidth, state->displayHeight});
        }
      } else if (chunk && chunk->data && chunk->length > 0) {
        if (s->events.client_cursor_chunk) {
          s->events.client_cursor_chunk({chunk->shapeId, chunk->width, chunk->height, chunk->hotX, chunk->hotY, chunk->offset,
                                         {chunk->data, chunk->data + chunk->length}});
        }
      }
    }

    static void rumble(unsigned short pad, unsigned short low, unsigned short high) {
      if (auto *s = current.load(); s && pad < 16) {
        s->events.rumble(static_cast<uint8_t>(pad), low, high);
      }
    }

    static int video_setup(int, int width, int height, int fps, void *, int) {
      if (auto *s = current.load()) {
        s->events.format(s->codec, width, height, fps);
      }
      return 0;
    }

    static int video_unit(PDECODE_UNIT unit) {
      auto *s = current.load();
      if (!s) {
        return DR_OK;
      }
      video_frame_t f;
      f.packet = std::make_shared<bytes_t>();
      f.packet->reserve(video_header_size + static_cast<size_t>(unit->fullLength));
      f.packet->resize(video_header_size);
      for (const LENTRY *e = unit->bufferList; e; e = e->next) {
        const auto *p = reinterpret_cast<const uint8_t *>(e->data);
        f.packet->insert(f.packet->end(), p, p + e->length);
      }
      f.number = static_cast<uint32_t>(unit->frameNumber);
      f.pts_us = unit->presentationTimeUs;
      f.key = unit->frameType == FRAME_TYPE_IDR;
      s->events.video(std::move(f));
      return DR_OK;
    }

    static int audio_init(int, const POPUS_MULTISTREAM_CONFIGURATION config, void *, int) {
      // 瀏覽器端固定用 48 kHz 雙聲道 10 ms；談成別的格式代表 server 不相容，早點失敗比播出雜音好
      if (config->sampleRate != 48000 || config->channelCount != 2 || config->streams != 1) {
        log::print(log::error, "[stream] unexpected audio format: {} Hz, {} channels", config->sampleRate, config->channelCount);
        return -1;
      }
      log::print(log::debug, "[stream] audio {} samples per packet", config->samplesPerFrame);
      return 0;
    }

    static void audio_sample(char *data, int length) {
      auto *s = current.load();
      if (!s) {
        return;
      }
      const auto seq = s->audio_seq++;
      const auto at = static_cast<uint32_t>(now_ms());  // 頁面靠它分辨「主機沒有聲音」與「路上晚到」
      if (!data || length <= 0) {
        return;  // 掉了一包：序號照樣往前，瀏覽器才知道要補空檔
      }
      auto packet = std::make_shared<bytes_t>(audio_header_size + static_cast<size_t>(length));
      auto &b = *packet;
      b[0] = 2;
      b[1] = audio_clock_flag;
      b[2] = static_cast<uint8_t>(seq);
      b[3] = static_cast<uint8_t>(seq >> 8);
      for (int i = 0; i < 4; ++i) {
        b[4 + i] = static_cast<uint8_t>(at >> (8 * i));
      }
      std::memcpy(b.data() + audio_header_size, data, static_cast<size_t>(length));
      s->events.audio(std::move(packet));
    }
  };

  moonlight_session_t::moonlight_session_t(const host_client_t &client):
      host {client},
      queue {[this](const input_event_t &e) {
        return deliver(e);
      }} {
  }

  moonlight_session_t::~moonlight_session_t() {
    stop(false);
    if (worker.joinable()) {
      worker.join();
    }
  }

  void moonlight_session_t::start(stream_request_t r, stream_events_t e) {
    if (worker.joinable()) {
      worker.join();  // 上一場已經送出 ended，這裡只是等執行緒收尾
    }
    request = std::move(r);
    events = std::move(e);
    stop_requested = quit_requested = terminated = false;
    terminate_code = 0;
    wanted_kbps = wanted_fps = 0;
    audio_seq = 0;
    worker = std::thread {[this] {
      run();
    }};
  }

  void moonlight_session_t::stop(bool quit_app) {
    std::lock_guard lock {control};
    stop_requested = true;
    quit_requested = quit_requested || quit_app;
    LiInterruptConnection();
    wake.notify_all();
  }

  void moonlight_session_t::set_bitrate(int kbps, int fps) {
    std::lock_guard lock {control};
    wanted_kbps = kbps;
    wanted_fps = fps;
    wake.notify_all();
  }

  void moonlight_session_t::run() {
    auto result = session();
    bool quit;
    {
      std::lock_guard lock {control};
      quit = quit_requested;
    }
    if (quit && !host.cancel()) {
      log::print(log::warning, "[stream] the host did not close the application");
    }
    const auto done = events.ended;
    done(std::move(result));
  }

  std::optional<stream_end_t> moonlight_session_t::launch(launch_params_t &p, launch_result_t &r, const server_info_t &info) {
    const bool others = info.current_app != 0 && info.has_owner && !info.owned;
    if (others && !request.takeover) {
      return stream_end_t {"busy", {}, info.owner_name};
    }
    // 同一個程式就接著用（別人的也一樣，走到這裡表示使用者確認過要接手）；其他情形走 /launch，由 server 收掉舊的
    const bool resume = info.current_app == request.app;
    r = host.launch(resume ? "resume" : "launch", p);
    if (resume && !r.ok && r.status != 0 && !r.busy) {
      // 只有「剛好在這中間結束了」才重新啟動。其他失敗（例如編碼器暫時探測不過）改走 /launch 會把正在跑的程式關掉
      if (const auto now = host.server_info(); now && now->current_app == 0) {
        r = host.launch("launch", p);
      }
    }
    if (r.ok) {
      return std::nullopt;
    }
    if (r.busy) {
      return stream_end_t {"busy", {}, r.owner};
    }
    log::print(log::warning, "[stream] the host refused to start the application (status {})", r.status);
    return stream_end_t {"error", r.message, {}};
  }

  stream_end_t moonlight_session_t::session() {
    const auto stopped = [this] {
      std::lock_guard lock {control};
      return stop_requested;
    };
    const auto info = host.server_info();
    if (!info) {
      return {"error", "host_unreachable", {}};
    }
    const auto chosen = std::find_if(request.codecs.begin(), request.codecs.end(), [&](codec_e c) {
      return host_encodes(info->codec_mode_support, c);
    });
    if (chosen == request.codecs.end()) {
      return {"error", "no_common_codec", {}};
    }
    codec = *chosen;

    STREAM_CONFIGURATION sc;
    LiInitializeStreamConfiguration(&sc);
    sc.width = request.width;
    sc.height = request.height;
    sc.fps = request.fps;
    sc.bitrate = stream_kbps_for(request.limit_kbps);
    sc.packetSize = packet_size;
    sc.streamingRemotely = STREAM_CFG_LOCAL;
    sc.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    sc.supportedVideoFormats = video_format(codec);
    sc.colorSpace = COLORSPACE_REC_709;
    sc.colorRange = COLOR_RANGE_LIMITED;
    sc.encryptionFlags = ENCFLG_NONE;
    sc.autoAdjustBitrate = 0;  // loopback 上量不到真正的網路，由閘道自己調

    launch_params_t p;
    p.app = request.app;
    p.width = request.width;
    p.height = request.height;
    p.fps = request.fps;
    p.takeover = request.takeover;
    p.motion_codec = !request.motion ? -1 : codec == codec_e::h264 ? 0 : codec == codec_e::hevc ? 1 : 2;
    const auto secret = random_bytes(20);
    std::copy_n(secret.begin(), 16, p.ri_key.begin());
    std::memcpy(sc.remoteInputAesKey, p.ri_key.data(), 16);
    std::memset(sc.remoteInputAesIv, 0, sizeof(sc.remoteInputAesIv));
    std::memcpy(sc.remoteInputAesIv, secret.data() + 16, 4);
    p.ri_key_id = static_cast<int32_t>(static_cast<uint32_t>(secret[16]) << 24 | static_cast<uint32_t>(secret[17]) << 16 | static_cast<uint32_t>(secret[18]) << 8 | secret[19]);
    p.client_cursor = request.client_cursor;
    p.surround_audio_info = SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(AUDIO_CONFIGURATION_STEREO);
    p.extra_query = LiGetLaunchUrlQueryParameters();

    if (stopped()) {
      return {"quit", {}, {}};
    }
    launch_result_t launched;
    if (auto failure = launch(p, launched, *info)) {
      return *failure;
    }
    if (stopped()) {
      return {"quit", {}, {}};
    }
    // §CLIENT-CURSOR：主機回了 <VipleStreamClientCursor>1 才在 StreamConfig 打開（跟桌面端 session.cpp 同一條）：
    // 打開了 common-c 才送 0x5516 給上面的回呼、LiSendClientCursorDraw 才真的送得出去；沒協商成整場照舊。
    sc.clientCursor = request.client_cursor && launched.client_cursor ? 1 : 0;
    if (request.client_cursor) {
      log::print(log::info, "[stream] client cursor {}", launched.client_cursor ? "on" : "off (the host did not accept it)");
    }
    events.stage("connecting");

    SERVER_INFORMATION si;
    LiInitializeServerInformation(&si);
    si.address = "127.0.0.1";
    si.serverInfoAppVersion = info->app_version.c_str();
    si.serverInfoGfeVersion = info->gfe_version.c_str();
    si.rtspSessionUrl = launched.session_url.empty() ? nullptr : launched.session_url.c_str();
    si.serverCodecModeSupport = info->codec_mode_support;

    CONNECTION_LISTENER_CALLBACKS cl;
    LiInitializeConnectionCallbacks(&cl);
    cl.stageStarting = callbacks_t::stage_starting;
    cl.stageFailed = callbacks_t::stage_failed;
    cl.connectionTerminated = callbacks_t::terminated;
    cl.logMessage = silent_log;
    cl.rumble = callbacks_t::rumble;
    cl.clientCursor = callbacks_t::client_cursor;  // §CLIENT-CURSOR

    DECODER_RENDERER_CALLBACKS dr;
    LiInitializeVideoCallbacks(&dr);
    dr.setup = callbacks_t::video_setup;
    dr.submitDecodeUnit = callbacks_t::video_unit;
    // 只是把資料轉出去，不會卡住接收執行緒
    dr.capabilities = CAPABILITY_DIRECT_SUBMIT;

    AUDIO_RENDERER_CALLBACKS ar;
    LiInitializeAudioCallbacks(&ar);
    ar.init = callbacks_t::audio_init;
    ar.decodeAndPlaySample = callbacks_t::audio_sample;
    // SLOW_OPUS_DECODER：server 才會用 10 ms 一包（5 ms 的話封包標頭比聲音還大）
    ar.capabilities = CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SLOW_OPUS_DECODER;

    {
      std::lock_guard lock {input};
      cursor_client_draws = false;  // 上一場（含沒連成的）留下的要求不可帶進來
    }
    current = this;
    const int rc = LiStartConnection(&si, &sc, &cl, &dr, &ar, nullptr, 0, nullptr, 0);
    if (rc != 0) {
      current = nullptr;
      if (stopped()) {
        return {"quit", {}, {}};
      }
      log::print(log::warning, "[stream] connection failed ({})", rc);
      return {"error", "connection_failed", {}};
    }
    set_live(true);
    events.stage("streaming");
    log::print(log::info, "[stream] connected");

    stream_end_t end;
    {
      std::unique_lock lock {control};
      bool warned = false;
      auto cursor = cursor_e::unknown;
      for (;;) {
        // common-c 只留最新的游標狀態、不會通知，所以每 50 ms 看一次
        wake.wait_for(lock, std::chrono::milliseconds {50}, [&] {
          return stop_requested || terminated || wanted_kbps != 0;
        });
        if (stop_requested || terminated) {
          break;
        }
        if (const auto now = cursor_from(LiGetServerCursorState()); now != cursor) {
          cursor = now;
          events.cursor(now);
        }
        if (wanted_kbps == 0) {
          continue;
        }
        const int kbps = std::exchange(wanted_kbps, 0);
        const int fps = wanted_fps;
        lock.unlock();
        const auto reply = host.set_bitrate(kbps, fps);
        if (reply.status == 200) {
          events.bitrate(reply.kbps, reply.max_kbps, reply.fps);
        } else {
          events.bitrate(-1, 0, 0);  // §REVIEW-1223 R2 L2：不回報的話，碼率那邊會以為已經照做，不再要求
          if (!warned) {
            warned = true;
            log::print(log::warning, "[stream] the host did not accept the bitrate change (HTTP {})", reply.status);
          }
        }
        lock.lock();
      }
      const bool stopped = stop_requested;
      const int code = terminate_code;
      lock.unlock();
      // 被別的裝置接手時主機只是把連線收掉，看起來跟斷線一樣；問一次主機現在是誰在用，才說得出原因
      const bool taken = !stopped && [&] {
        const auto now = host.server_info();
        return now && now->current_app != 0 && now->has_owner && !now->owned;
      }();
      if (stopped) {
        end = {"quit", {}, {}};
      } else if (taken) {
        log::print(log::info, "[stream] another device took over (error {})", code);
        end = {"replaced", {}, {}};
      } else if (code == ML_ERROR_GRACEFUL_TERMINATION) {
        end = {"host", {}, {}};
      } else {
        log::print(log::warning, "[stream] terminated with error {}", code);
        end = {"error", code == ML_ERROR_PROTECTED_CONTENT ? "protected_content" : code == ML_ERROR_NO_VIDEO_TRAFFIC || code == ML_ERROR_NO_VIDEO_FRAME ? "no_video" : "connection_lost", {}};
      }
    }
    set_live(false);
    LiStopConnection();
    current = nullptr;
    return end;
  }

  // ── 輸入 ─────────────────────────────────────────────────────────────────

  void moonlight_session_t::set_live(bool on) {
    {
      std::lock_guard lock {input};
      live = on;
      touch_unsupported = false;
      mouse_finger.reset();
      queue.clear();
      queue_wake.notify_all();
      // §CLIENT-CURSOR：頁面在連線途中就換好指標時，那一則送不出去、上層又以為送過了；不補的話畫面上會一直有兩個游標
      if (on && cursor_client_draws) {
        LiSendClientCursorDraw(true);
      } else if (!on) {
        cursor_client_draws = false;
      }
    }
    if (feeder.joinable()) {
      feeder.join();
    }
    if (on) {
      feeder = std::thread {[this] {
        feed();
      }};
    }
  }

  void moonlight_session_t::feed() {
    // 不放在場次那條執行緒：它換碼率時會等主機回應，這段時間還沒送出的「放開」不能跟著等
    std::unique_lock lock {input};
    while (live) {
      if (queue.empty()) {
        queue_wake.wait(lock);
      } else {
        queue_wake.wait_for(lock, std::chrono::milliseconds {10});
      }
      if (live) {
        queue.pump(now_ms());
      }
    }
  }

  void moonlight_session_t::enqueue(input_event_t e) {
    std::lock_guard lock {input};
    if (!live) {
      return;
    }
    queue.push(std::move(e), now_ms());
    if (!queue.empty()) {
      queue_wake.notify_all();
    }
  }

  void moonlight_session_t::client_cursor_draw(bool client_draws) {
    std::lock_guard lock {input};
    cursor_client_draws = client_draws;  // 還沒連上（主機的游標狀態會比「已連線」早到）就先記著，set_live 補送
    if (live) {
      LiSendClientCursorDraw(client_draws);  // 沒協商到時 common-c 自己回 -1、不送東西
    }
  }

  void moonlight_session_t::request_idr() {
    std::lock_guard lock {input};
    if (live) {
      LiRequestIdrFrame();
    }
  }

  void moonlight_session_t::mouse_move(int16_t dx, int16_t dy) {
    input_event_t e {.kind = input_event_t::kind_e::move};
    e.dx = dx;
    e.dy = dy;
    enqueue(std::move(e));
  }

  void moonlight_session_t::mouse_position(uint16_t x, uint16_t y) {
    input_event_t e {.kind = input_event_t::kind_e::position};
    e.px = x;
    e.py = y;
    enqueue(std::move(e));
  }

  void moonlight_session_t::mouse_button(uint8_t button, bool down) {
    enqueue({.kind = input_event_t::kind_e::button, .id = button, .down = down});
  }

  void moonlight_session_t::scroll(int16_t dy, int16_t dx) {
    if (dy != 0) {
      input_event_t e {.kind = input_event_t::kind_e::wheel};
      e.dy = dy;
      enqueue(std::move(e));
    }
    if (dx != 0) {
      input_event_t e {.kind = input_event_t::kind_e::hwheel};
      e.dx = dx;
      enqueue(std::move(e));
    }
  }

  void moonlight_session_t::key(uint16_t vk, bool down, uint8_t mods) {
    enqueue({.kind = input_event_t::kind_e::key, .id = vk, .down = down, .mods = mods});
  }

  void moonlight_session_t::touch(touch_e ev, uint32_t id, float x, float y, float pressure) {
    input_event_t e {.kind = input_event_t::kind_e::touch, .id = id};
    e.action = ev;
    e.x = x;
    e.y = y;
    e.pressure = pressure;
    enqueue(std::move(e));
  }

  void moonlight_session_t::pad_arrival(uint8_t slot, uint16_t mask, uint8_t type, bool rumble) {
    input_event_t e {.kind = input_event_t::kind_e::arrival, .id = slot};
    e.mask = mask;
    e.type = type;
    e.rumble = rumble;
    enqueue(std::move(e));
  }

  void moonlight_session_t::pad_state(uint8_t slot, uint16_t mask, const pad_state_t &state) {
    input_event_t e {.kind = input_event_t::kind_e::pad, .id = slot};
    e.mask = mask;
    e.pad = state;
    enqueue(std::move(e));
  }

  void moonlight_session_t::text(int conn, std::string_view utf8) {
    std::lock_guard lock {input};
    if (!live) {
      return;
    }
    if (!queue.text(conn, utf8, now_ms())) {
      log::print(log::warning, "[input] too much text is waiting; {} bytes were not typed", utf8.size());
    }
    if (!queue.empty()) {
      queue_wake.notify_all();
    }
  }

  void moonlight_session_t::cancel_text(int conn) {
    std::lock_guard lock {input};
    queue.cancel_text(conn);
  }

  bool moonlight_session_t::deliver(const input_event_t &e) {
    using kind_e = input_event_t::kind_e;
    // LiSend* 直接回傳它佇列的結果：2＝滿了（LinkedBlockingQueue.h 的 LBQ_BOUND_EXCEEDED）。其他失敗再送也一樣
    constexpr int queue_full = 2;
    int rc = 0;
    switch (e.kind) {
      case kind_e::move:
        LiSendMouseMoveEvent(e.dx, e.dy);
        return true;  // 滿了的時候位移已經加進它自己的累計，下一次移動會一起送；再送一次就變成兩倍
      case kind_e::position:
        rc = LiSendMousePositionEvent(static_cast<short>(e.px / 2), static_cast<short>(e.py / 2), 32767, 32767);
        break;
      case kind_e::button:
        rc = LiSendMouseButtonEvent(e.down ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, static_cast<int>(e.id));
        break;
      case kind_e::wheel:
        rc = LiSendHighResScrollEvent(e.dy);
        break;
      case kind_e::hwheel:
        rc = LiSendHighResHScrollEvent(e.dx);
        break;
      case kind_e::key:
        rc = LiSendKeyboardEvent2(static_cast<short>(0x8000 | e.id), e.down ? KEY_ACTION_DOWN : KEY_ACTION_UP, static_cast<char>(e.mods), 0);
        break;
      case kind_e::touch:
        if (!touch_unsupported) {
          static constexpr uint8_t types[] {LI_TOUCH_EVENT_HOVER, LI_TOUCH_EVENT_DOWN, LI_TOUCH_EVENT_UP, LI_TOUCH_EVENT_MOVE, LI_TOUCH_EVENT_CANCEL, LI_TOUCH_EVENT_CANCEL_ALL};
          rc = LiSendTouchEvent(types[static_cast<uint8_t>(e.action)], e.id, e.x, e.y, e.pressure, 0, 0, LI_ROT_UNKNOWN);
          if (rc != LI_ERR_UNSUPPORTED) {
            break;
          }
          touch_unsupported = true;
          log::print(log::info, "[stream] the host has no touch input; the first finger acts as the mouse");
        }
        rc = emulate_touch(e);
        break;
      case kind_e::arrival:
        {
          constexpr uint32_t buttons = 0xF7FF;  // 標準手把（含 Guide）；背鍵與觸控板有沒有，網頁不一定知道
          rc = LiSendControllerArrivalEvent(static_cast<uint8_t>(e.id), e.mask, e.type, buttons, static_cast<uint16_t>(LI_CCAP_ANALOG_TRIGGERS | (e.rumble ? LI_CCAP_RUMBLE : 0)));
          break;
        }
      case kind_e::pad:
        rc = LiSendMultiControllerEvent(static_cast<short>(e.id), static_cast<short>(e.mask), static_cast<int>(e.pad.buttons), e.pad.lt, e.pad.rt, e.pad.lx, e.pad.ly, e.pad.rx, e.pad.ry);
        break;
      case kind_e::text:
        rc = LiSendUtf8TextEvent(e.text.data(), static_cast<unsigned int>(e.text.size()));
        break;
    }
    return rc != queue_full;
  }

  /// 可能因為佇列滿了再叫一次同樣的內容，所以送成了才記狀態
  int moonlight_session_t::emulate_touch(const input_event_t &e) {
    const auto move = [&] {
      return LiSendMousePositionEvent(static_cast<short>(e.x * 32767), static_cast<short>(e.y * 32767), 32767, 32767);
    };
    int rc = 0;
    if (e.action == touch_e::down && !mouse_finger) {
      rc = move();
      if (rc == 0) {
        rc = LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);
      }
      if (rc == 0) {
        mouse_finger = e.id;
      }
    } else if (e.action == touch_e::move && mouse_finger == e.id) {
      rc = move();
    } else if (mouse_finger && (e.action == touch_e::cancel_all || ((e.action == touch_e::up || e.action == touch_e::cancel) && mouse_finger == e.id))) {
      rc = LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
      if (rc == 0) {
        mouse_finger.reset();
      }
    }
    return rc;
  }
}  // namespace gw
