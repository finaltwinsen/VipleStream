/**
 * @file page_harness.cpp
 * @brief 端到端測試：真的 HTTP／WebSocket／WebRTC 與場次邏輯，串流來源換成一個預先編好的 H.264 檔。
 *
 * 用法：page_harness <annex-b 檔，要有 AUD，每個 GOP 從 IDR 開始> <寬> <高> <fps>，設定 JSON 從 stdin 給（與正式的閘道相同）。
 * 只在單獨建置時編（不會進發佈）。搭配 page_check.mjs 用 headless Chrome 跑真正的前端。
 */
#include "codec_info.h"
#include "backend.h"
#include "config.h"
#include "controller.h"
#include "http_server.h"
#include "log.h"

#include <atomic>
#include <boost/asio.hpp>
#include <cmath>
#include <iostream>
#include <numbers>
#include <opus/opus.h>
#include <thread>

using namespace gw;

namespace {
  struct unit_t {
    size_t begin;
    size_t end;
    bool key;
  };

  /// 依 AUD（type 9）切成一幀一幀
  std::vector<unit_t> split(const std::string &d) {
    std::vector<unit_t> units;
    for (size_t i = 0; i + 4 < d.size(); ++i) {
      if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1) {
        continue;
      }
      const int type = d[i + 3] & 0x1F;
      if (type == 9) {
        const size_t at = i > 0 && d[i - 1] == 0 ? i - 1 : i;
        if (!units.empty()) {
          units.back().end = at;
        }
        units.push_back({at, d.size(), false});
      } else if (type == 5 && !units.empty()) {
        units.back().key = true;
      }
      i += 3;
    }
    return units;
  }

  class file_backend_t final: public stream_backend_t {
  public:
    file_backend_t(std::string file, int w, int h, int f):
        data {std::move(file)},
        units {split(data)},
        width {w},
        height {h},
        fps {f} {
      log::print(log::info, "[fake] {} frames", units.size());
    }

    ~file_backend_t() override {
      stopping = true;
      if (thread.joinable()) {
        thread.join();
      }
    }

    void start(stream_request_t r, stream_events_t e) override {
      if (thread.joinable()) {
        thread.join();
      }
      stopping = false;
      need_key = true;
      log::print(log::info, "[fake] start app={} {}x{}@{} start_kbps={}", r.app, r.width, r.height, r.fps, r.start_kbps);
      every = 1;
      reply = e.bitrate;
      thread = std::thread {[this, e = std::move(e)] {
        run(e);
      }};
    }

    void stop(bool quit) override {
      log::print(log::info, "[fake] stop quit={}", quit);
      stopping = true;
    }

    void request_idr() override {
      ++idr_requests;
      log::print(log::info, "[fake] key frame requested");
      need_key = true;
    }

    void client_cursor_draw(bool draws) override {
      log::print(log::info, "[fake] client cursor draw {}", draws);
    }

    void set_bitrate(int kbps, int f) override {
      log::print(log::info, "[fake] bitrate {} fps {}", kbps, f);
      target_kbps = kbps;
      if (f > 0) {
        every = std::max(1, fps / f);
      }
      if (reply) {
        reply(kbps, 0, fps / every);
      }
    }

    void mouse_move(int16_t x, int16_t y) override {
      log::print(log::info, "[input] rel {} {}", x, y);
    }

    void mouse_position(uint16_t x, uint16_t y) override {
      log::print(log::info, "[input] abs {} {}", x, y);
    }

    void mouse_button(uint8_t b, bool d) override {
      log::print(log::info, "[input] button {} {}", b, d);
    }

    void scroll(int16_t y, int16_t x) override {
      log::print(log::info, "[input] wheel {} {}", y, x);
    }

    void key(uint16_t vk, bool d, uint8_t m) override {
      log::print(log::info, "[input] key {} {} {}", vk, d, m);
    }

    void touch(touch_e e, uint32_t id, float x, float y, float) override {
      log::print(log::info, "[input] touch {} {} {:.2f} {:.2f}", static_cast<int>(e), id, x, y);
    }

    void pad_arrival(uint8_t s, uint16_t, uint8_t, bool) override {
      log::print(log::info, "[input] pad {} arrived", s);
    }

    void pad_state(uint8_t s, uint16_t, const pad_state_t &p) override {
      log::print(log::info, "[input] pad {} {:x}", s, p.buttons);
    }

    void cancel_text(int) override {}

    void text(int, std::string_view s) override {
      log::print(log::info, "[input] text length {}", s.size());
    }

  private:
    /// 左 440 Hz、右 1200 Hz，跟 server 一樣的 10 ms 立體聲：頁面真的有放出聲音才量得到
    shared_bytes_t tone(uint16_t seq) {
      constexpr int frame = 480;
      if (!opus) {
        int error = 0;
        opus = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
      }
      std::array<int16_t, frame * 2> pcm;
      for (int i = 0; i < frame; ++i) {
        const double t = 2 * std::numbers::pi * (seq % 100 * frame + i) / 48000;  // 兩個頻率每秒都剛好整數個週期
        pcm[i * 2] = static_cast<int16_t>(9000 * std::sin(440 * t));
        pcm[i * 2 + 1] = static_cast<int16_t>(9000 * std::sin(1200 * t));
      }
      auto a = std::make_shared<bytes_t>(1500);
      (*a)[0] = 2;
      (*a)[1] = audio_clock_flag;
      (*a)[2] = static_cast<uint8_t>(seq);
      (*a)[3] = static_cast<uint8_t>(seq >> 8);
      const auto at = static_cast<uint32_t>(now_ms());
      for (int i = 0; i < 4; ++i) {
        (*a)[4 + i] = static_cast<uint8_t>(at >> (8 * i));
      }
      a->resize(audio_header_size + std::max(0, opus_encode(opus, pcm.data(), frame, a->data() + audio_header_size, 1400)));
      return a;
    }

    void run(const stream_events_t &e) {
      using clock = std::chrono::steady_clock;
      std::this_thread::sleep_for(std::chrono::milliseconds {100});
      e.stage("connecting");
      std::this_thread::sleep_for(std::chrono::milliseconds {100});
      e.format(codec_e::h264, width, height, fps);
      e.stage("streaming");
      const auto begin = clock::now();
      double due = 0;  // 微秒
      uint32_t number = 0;
      uint16_t seq = 0;
      size_t at = 0;
      while (!stopping) {
        const auto elapsed = std::chrono::microseconds {static_cast<int64_t>(due)};
        due += 1e6 * every / fps;
        std::this_thread::sleep_until(begin + elapsed);
        for (; seq * 10000ll < elapsed.count(); ++seq) {
          e.audio(tone(seq));
        }
        if (need_key.exchange(false)) {
          while (!units[at].key) {
            at = (at + 1) % units.size();
          }
        }
        const auto &u = units[at];
        at = (at + 1) % units.size();
        video_frame_t f;
        f.packet = std::make_shared<bytes_t>(video_header_size);
        f.packet->insert(f.packet->end(), data.begin() + static_cast<ptrdiff_t>(u.begin), data.begin() + static_cast<ptrdiff_t>(u.end));
        // 檔案本身的碼率不會變：不到目標的部分用填充 NAL 補足，碼率規則才看得到自己調整的效果
        const size_t wanted = static_cast<size_t>(target_kbps.load()) * 125 * static_cast<size_t>(every) / static_cast<size_t>(fps);
        if (const auto size = f.packet->size() - video_header_size; size + 6 < wanted) {
          bytes_t filler {0, 0, 0, 1, 0x0C};
          filler.insert(filler.end(), wanted - size - 6, 0xFF);
          filler.push_back(0x80);
          // 動態向量一定要是最後一個單位
          const auto tail = motion_offset(codec_e::h264, std::span {*f.packet}.subspan(video_header_size));
          f.packet->insert(f.packet->begin() + static_cast<ptrdiff_t>(video_header_size + tail), filler.begin(), filler.end());
        }
        f.number = number++;
        f.pts_us = static_cast<uint64_t>(elapsed.count());
        f.key = u.key;
        e.video(std::move(f));
      }
      e.ended({"quit", {}, {}});
    }

    std::string data;
    std::vector<unit_t> units;
    int width;
    int height;
    int fps;
    std::atomic<bool> stopping {};
    std::atomic<bool> need_key {};
    std::atomic<int> idr_requests {};
    std::atomic<int> target_kbps {};
    std::atomic<int> every {1};  ///< 每幾張送一張（主機減半時的樣子）
    std::function<void(int, int, int)> reply;
    std::thread thread;
    OpusEncoder *opus {};
  };
}  // namespace

int main(int argc, char **argv) {
  if (argc != 5) {
    return 2;
  }
  std::string line;
  std::getline(std::cin, line);
  std::string error;
  const auto config = parse_config(line, error);
  const auto file = read_file(path_from_utf8(argv[1]), 256 * 1024 * 1024);
  if (!config || !file) {
    std::cerr << "bad arguments: " << error << "\n";
    return 2;
  }
  log::set_level(config->log_level);
  boost::asio::io_context io {1};
  auth_t auth {config->state_dir};
  const host_client_t host {config->http_port, config->token};
  file_backend_t backend {*file, std::atoi(argv[2]), std::atoi(argv[3]), std::atoi(argv[4])};
  controller_t controller {io, backend, auth, {config->port, config->bind_address, {}}};
  http_server_t server {io, *config, auth, host, controller};
  server.start();
  log::print(log::info, "[http] listening on port {}", server.port());
  std::thread {[] {
    while (std::getchar() != EOF) {
    }
    std::_Exit(0);
  }}.detach();
  io.run();
  return 0;
}
