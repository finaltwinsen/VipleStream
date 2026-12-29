/**
 * @file rtc_peer.cpp
 */
#include "rtc_peer.h"

#include "admission.h"
#include "audio_pack.h"
#include "log.h"
#include "rate_control.h"
#include "rtc_audio.h"
#include "rtc_video.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <rtc/rtc.hpp>
#include <thread>
#include <utility>

#ifdef _WIN32
  #include <windows.h>
#endif

namespace gw {
  namespace {
    constexpr int playout_delay_id = 5;
    constexpr const char *playout_delay_uri = "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay";
    constexpr size_t max_input_message = 1024;
    constexpr int sound_payload = 111;
    constexpr uint64_t sound_trial_ms = 5000;  ///< 這麼久都沒說 RTP 的聲音收得到：舊的頁面，或瀏覽器拿不到原始封包

    uint32_t random_u32() {
      const auto b = random_bytes(4);
      return static_cast<uint32_t>(b[0]) << 24 | static_cast<uint32_t>(b[1]) << 16 | static_cast<uint32_t>(b[2]) << 8 | b[3];
    }

    /// 從 RTCP 接收報告讀出「瀏覽器實際收到哪裡」：只有這個能證明影像真的到了，光看 ICE 接通不行
    class report_watcher_t final: public rtc::MediaHandler {
    public:
      report_watcher_t(uint32_t our_ssrc, std::function<void(rtc_report_t)> callback):
          ssrc {our_ssrc},
          on_report {std::move(callback)} {
      }

      void incoming(rtc::message_vector &messages, const rtc::message_callback &) override {
        for (const auto &m : messages) {
          if (m && m->type == rtc::Message::Control) {
            parse(reinterpret_cast<const uint8_t *>(m->data()), m->size());
          }
        }
      }

    private:
      /// 現在的 NTP 時間的中間 32 位元，跟函式庫送方報告裡的同一個時鐘
      static uint32_t ntp_middle() {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const auto seconds = static_cast<uint64_t>(us / 1000000) + 2208988800ull;
        return static_cast<uint32_t>(seconds << 16 | static_cast<uint64_t>(us % 1000000) * 65536 / 1000000);
      }

      static uint32_t be32(const uint8_t *p) {
        return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
      }

      void parse(const uint8_t *p, size_t size) {
        while (size >= 8 && p[0] >> 6 == 2) {
          const size_t length = (static_cast<size_t>(p[2] << 8 | p[3]) + 1) * 4;
          if (length > size) {
            return;
          }
          // 201＝RR（報告從第 8 位元組開始），200＝SR（中間多 20 位元組的送方資訊）
          const size_t first = p[1] == 201 ? 8 : p[1] == 200 ? 28 : length;
          for (size_t i = 0, at = first; i < (p[0] & 0x1Fu) && at + 24 <= length; ++i, at += 24) {
            if (be32(p + at) == ssrc) {
              rtc_report_t r;
              r.highest_seq = static_cast<uint16_t>(be32(p + at + 8));
              // 累計掉包是 24 位元有號數
              r.cumulative_lost = static_cast<int32_t>(be32(p + at + 4) << 8) >> 8;
              r.jitter = be32(p + at + 12);
              // 對方把最近收到的那份送方報告的時間與「收到之後過了多久」帶回來，單位都是 1/65536 秒
              if (const auto echoed = be32(p + at + 16); echoed != 0) {
                const auto rtt = static_cast<int32_t>(ntp_middle() - echoed - be32(p + at + 20));
                if (rtt >= 0 && rtt < 60 * 65536) {
                  r.rtt_ms = static_cast<int>(static_cast<int64_t>(rtt) * 1000 / 65536);
                }
              }
              on_report(r);
            }
          }
          p += length;
          size -= length;
        }
      }

      uint32_t ssrc;
      std::function<void(rtc_report_t)> on_report;
    };

    struct counters_t {
      std::atomic<uint64_t> sent {};
      std::atomic<uint64_t> nacks {};
      std::atomic<uint64_t> resent {};
    };

    /// 函式庫的補送，外面包一層數它收到與送出幾個
    class nack_counter_t final: public rtc::MediaHandler {
    public:
      nack_counter_t(size_t packets, std::shared_ptr<counters_t> c):
          responder {packets},
          counters {std::move(c)} {
      }

      void media(const rtc::Description::Media &desc) override {
        responder.media(desc);
      }

      void incoming(rtc::message_vector &messages, const rtc::message_callback &send) override {
        for (const auto &m : messages) {
          if (m && m->type == rtc::Message::Control) {
            count(reinterpret_cast<const uint8_t *>(m->data()), m->size());
          }
        }
        responder.incoming(messages, [&](rtc::message_ptr m) {
          ++counters->resent;
          send(std::move(m));
        });
      }

      void outgoing(rtc::message_vector &messages, const rtc::message_callback &send) override {
        responder.outgoing(messages, send);
      }

    private:
      void count(const uint8_t *p, size_t size) {
        while (size >= 4) {
          const size_t length = (static_cast<size_t>(p[2] << 8 | p[3]) + 1) * 4;
          if (length > size) {
            return;
          }
          counters->nacks += p[1] == 205 && (p[0] & 0x1F) == 1;
          p += length;
          size -= length;
        }
      }

      rtc::RtcpNackResponder responder;
      std::shared_ptr<counters_t> counters;
    };

    /// 等約 1.5 毫秒。Windows 一般的等待一次至少 15.6 毫秒，那樣一次又會送出一大批
    class short_wait_t {
    public:
      static constexpr int us = 1500;
#ifdef _WIN32
      short_wait_t():
          timer {CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS)} {
      }

      ~short_wait_t() {
        if (timer) {
          CloseHandle(timer);
        }
      }

      short_wait_t(const short_wait_t &) = delete;
      short_wait_t &operator=(const short_wait_t &) = delete;

      void operator()() const {
        LARGE_INTEGER due;
        due.QuadPart = -us * 10;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
          WaitForSingleObject(timer, 100);
        } else {
          Sleep(1);
        }
      }

    private:
      HANDLE timer;
#else
      void operator()() const {
        std::this_thread::sleep_for(std::chrono::microseconds {us});
      }
#endif
    };

    /// 影像封包的最後一站：一次太多時分散送出（規則見 burst_limit_t）。補送的封包不經過這裡，立刻送。
    class pacer_t final: public rtc::MediaHandler {
    public:
      explicit pacer_t(std::shared_ptr<counters_t> c):
          counters {std::move(c)},
          worker {[this] {
            run();
          }} {
      }

      ~pacer_t() override {
        stop();
      }

      void set_rate(int kbps) {
        std::lock_guard lock {mutex};
        limit.set_rate(kbps);
      }

      /// 之後不再送任何東西。要在軌道關掉之前從外面呼叫，不然執行緒可能握著軌道的最後一份參考
      void stop() {
        {
          std::lock_guard lock {mutex};
          stopped = true;
          queue.clear();
        }
        wake.notify_all();
        if (worker.joinable()) {
          worker.join();
        }
      }

      void outgoing(rtc::message_vector &messages, const rtc::message_callback &send) override {
        std::unique_lock lock {mutex};
        if (stopped) {
          messages.clear();
          return;
        }
        const auto now = now_us();
        rtc::message_vector pass;
        for (auto &m : messages) {
          counters->sent += m->type != rtc::Message::Control;
          if (queue.empty() && !sending && limit.take(now, m->size())) {
            pass.push_back(std::move(m));
          } else {
            waiting += m->size();
            queue.push_back(std::move(m));
          }
        }
        messages = std::move(pass);
        if (queue.empty()) {
          return;
        }
        limit.on_queued(waiting);
        // 前半段要先送出去，順序才不會亂；送完才讓執行緒接手
        for (auto &m : messages) {
          send(m);
        }
        messages.clear();
        output = send;
        lock.unlock();
        wake.notify_all();
      }

    private:
      static uint64_t now_us() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
      }

      void run() {
        const short_wait_t wait;
        std::unique_lock lock {mutex};
        for (;;) {
          wake.wait(lock, [&] {
            return stopped || !queue.empty();
          });
          if (stopped) {
            return;
          }
          rtc::message_vector batch;
          const auto now = now_us();
          while (!queue.empty() && limit.take(now, queue.front()->size())) {
            waiting -= queue.front()->size();
            batch.push_back(std::move(queue.front()));
            queue.pop_front();
          }
          const auto send = output;
          sending = true;
          lock.unlock();
          try {
            for (auto &m : batch) {
              send(m);
            }
          } catch (const std::exception &) {
            // 正在關
          }
          batch.clear();
          wait();
          lock.lock();
          sending = false;
        }
      }

      std::shared_ptr<counters_t> counters;
      std::mutex mutex;
      std::condition_variable wake;
      burst_limit_t limit;
      std::deque<rtc::message_ptr> queue;
      size_t waiting {};
      rtc::message_callback output;
      bool sending {};
      bool stopped {};
      std::thread worker;
    };

    struct video_dc_counters_t {
      std::atomic<uint64_t> frames {};
      std::atomic<uint64_t> packets {};
      std::atomic<uint64_t> resent {};
      std::atomic<uint64_t> dropped {};
      std::atomic<uint64_t> missing {};
    };

    /// 相容頁影像走 DataChannel 的送出節拍：關鍵幀一次整批送會把路上的緩衝衝掉，跟 RTP 那條
    /// pacer_t 一樣照目前碼率的幾倍分散送；重送的片排在新幀前面。還沒送的總量有上限，
    /// 塞滿就整幀停送（呼叫端記 dropped），不可以無限排在這裡。
    class dc_pacer_t final {
    public:
      explicit dc_pacer_t(std::shared_ptr<video_dc_counters_t> c):
          counters {std::move(c)},
          worker {[this] {
            run();
          }} {
      }

      ~dc_pacer_t() {
        stop();
      }

      void set_channel(std::shared_ptr<rtc::DataChannel> ch) {
        std::lock_guard lock {mutex};
        channel = std::move(ch);
      }

      void set_rate(int kbps) {
        std::lock_guard lock {mutex};
        limit.set_rate(kbps);
      }

      void stop() {
        {
          std::lock_guard lock {mutex};
          stopped = true;
          normal.clear();
          urgent.clear();
          queued = 0;
        }
        wake.notify_all();
        if (worker.joinable()) {
          worker.join();
        }
      }

      size_t queued_bytes() {
        std::lock_guard lock {mutex};
        return queued;
      }

      /// 整幀的片要一起排：排不下就回 false，一片都不排（半幀送出去也組不起來）
      bool enqueue(std::vector<std::shared_ptr<const bytes_t>> pieces) {
        size_t total = 0;
        for (const auto &p : pieces) {
          total += p->size();
        }
        {
          std::lock_guard lock {mutex};
          if (stopped || queued + total > max_queued_bytes) {
            return false;
          }
          for (auto &p : pieces) {
            queued += p->size();
            normal.push_back({std::move(p), false});
          }
        }
        wake.notify_all();
        return true;
      }

      void enqueue_resend(std::shared_ptr<const bytes_t> piece) {
        {
          std::lock_guard lock {mutex};
          if (stopped || queued + piece->size() > max_queued_bytes) {
            return;
          }
          queued += piece->size();
          urgent.push_back({std::move(piece), true});
        }
        wake.notify_all();
      }

    private:
      static constexpr size_t max_queued_bytes = 1024 * 1024;

      struct item_t {
        std::shared_ptr<const bytes_t> data;
        bool resend {};
      };

      std::optional<item_t> pop_front() {
        if (!urgent.empty()) {
          auto item = std::move(urgent.front());
          urgent.pop_front();
          queued -= item.data->size();
          return item;
        }
        if (!normal.empty()) {
          auto item = std::move(normal.front());
          normal.pop_front();
          queued -= item.data->size();
          return item;
        }
        return std::nullopt;
      }

      void run() {
        const short_wait_t wait;
        std::unique_lock lock {mutex};
        for (;;) {
          wake.wait(lock, [&] {
            return stopped || queued > 0;
          });
          if (stopped) {
            return;
          }
          std::vector<item_t> batch;
          const auto now = now_us();
          std::shared_ptr<rtc::DataChannel> channel_now = channel;
          size_t buffered = 0;
          try {
            buffered = channel_now ? channel_now->bufferedAmount() : 0;
          } catch (const std::exception &) {
            // 正在關
          }
          // channel 還沒開或已經積到停送點：先不添新的，免得在 SCTP 裡越排越久
          const bool usable = channel_now && video_dc_can_send(buffered);
          while (usable && queued > 0) {
            // 先看最前面那片的節拍額度，才從佇列拿
            const auto &front = urgent.empty() ? normal.front() : urgent.front();
            if (!limit.take(now, front.data->size())) {
              break;
            }
            batch.push_back(std::move(*pop_front()));
          }
          lock.unlock();
          if (usable) {
            for (auto &item : batch) {
              try {
                if (channel_now->isOpen()) {
                  channel_now->send(reinterpret_cast<const std::byte *>(item.data->data()),
                                    item.data->size());
                  ++counters->packets;
                  if (item.resend) {
                    ++counters->resent;
                  }
                }
              } catch (const std::exception &) {
                // 正在關；剩下的不送了
                break;
              }
            }
          }
          batch.clear();
          wait();
          lock.lock();
        }
      }

      static uint64_t now_us() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
      }

      std::shared_ptr<video_dc_counters_t> counters;
      std::mutex mutex;
      std::condition_variable wake;
      burst_limit_t limit;
      std::deque<item_t> normal;
      std::deque<item_t> urgent;  ///< 重送優先：頁面等這一片才組得起畫面
      size_t queued {};
      bool stopped {};
      std::thread worker;
      std::shared_ptr<rtc::DataChannel> channel;
    };

    void init_library() {
      static std::once_flag once;
      std::call_once(once, [] {
        // 函式庫的訊息含對方的位址與整份 SDP，只留警告以上，而且改走自己的 log
        rtc::InitLogger(rtc::LogLevel::Warning, [](rtc::LogLevel level, const std::string &) {
          log::write(log::debug, level <= rtc::LogLevel::Error ? "[rtc] library error" : "[rtc] library warning");
        });
        rtc::SctpSettings sctp;
        // 只管閘道送出去的（向量、走這裡的聲音）；按鍵是瀏覽器送的，管不到。60 與 300 毫秒在車上那種線路量不出差別，
        // 壅塞控制的種類與封包壽命也是：掉一批之後視窗縮到一兩個封包，聲音就排到幾秒後，所以聲音改走 RTP
        sctp.initialRetransmitTimeout = std::chrono::milliseconds {300};
        sctp.minRetransmitTimeout = std::chrono::milliseconds {60};
        sctp.delayedSackTime = std::chrono::milliseconds {10};
        // §REVIEW-1223 R2 存疑：預設 1 MB，要等它滿了 bufferedAmount() 才不是 0，前面的東西全部送完才輪得到新的聲音。
        // 掉封包時這條連線送得慢，向量（每秒好幾 Mb）會把它填滿：模擬 1% 掉包、來回 50～100 毫秒時，聲音晚好幾秒、丟三成以上。
        // 32 KB 夠好的線路用，塞住時聲音最多晚零點幾秒。不可以小於 maxMessageSize
        sctp.sendBufferSize = 32 * 1024;
        rtc::SetSctpSettings(sctp);
        // 每場只有少少幾條連線，不用每個核心開一條執行緒
        rtc::SetThreadPoolSize(2);
      });
    }
  }  // namespace

  struct rtc_peer_t::impl_t {
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> video;
    std::shared_ptr<rtc::Track> sound;
    std::shared_ptr<rtc::DataChannel> audio;
    std::shared_ptr<rtc::DataChannel> input;
    std::shared_ptr<rtc::DataChannel> move;
    std::shared_ptr<rtc::DataChannel> video_dc_channel;
    std::shared_ptr<dc_pacer_t> video_pacer;
    std::shared_ptr<video_dc_counters_t> video_counters {std::make_shared<video_dc_counters_t>()};
    video_dc_history_t video_history;
    uint16_t video_seq {};
    bool video_dc_enabled {};  ///< answer 帶 videoDc 且談成 audioOnly；offer 裡的通道在談成前不送影像
    std::shared_ptr<rtc::RtpPacketizationConfig> rtp;
    std::shared_ptr<pacer_t> pacer;
    std::shared_ptr<counters_t> counters {std::make_shared<counters_t>()};
    std::vector<rtc::Candidate> pending;  ///< answer 之前就到的候選，先加會丟例外
    bool answered {};
    bool audio_only {};  ///< 頁面要求只有 DataChannel 聲音（answer 帶 audioOnly，影像沒有 H.264）
    codec_e codec {};

    uint32_t sound_ssrc {};
    uint32_t sound_time {};
    uint16_t sound_seq {};
    std::optional<uint64_t> sound_since;
    bool sound_proven {};
    int stream_kbps {};
    audio_pack_t pack;
    std::shared_ptr<std::atomic<int>> sound_loss {std::make_shared<std::atomic<int>>()};  ///< 上次接收報告的千分比；取走就歸零
    audio_spare_t spare;
  };

  rtc_peer_t::rtc_peer_t(const rtc_config_t &config, codec_e codec, rtc_events_t events, bool data_only):
      impl {std::make_unique<impl_t>()} {
    init_library();
    rtc::Configuration rc;
    // 一個 UDP 埠供所有連線共用：要自己做埠轉發的人只需要開一個
    rc.enableIceUdpMux = true;
    rc.portRangeBegin = config.udp_port;
    rc.portRangeEnd = config.udp_port;
    if (!config.bind_address.empty()) {
      rc.bindAddress = config.bind_address;
    }
    rc.disableAutoNegotiation = true;  // 全部加完才產生一次 offer
    rc.maxMessageSize = 16 * 1024;
    // 行動網路與通道常低於 1500；寧可多幾個封包，也不要靠分段
    rc.mtu = 1200;
    if (!config.stun.empty()) {
      // libjuice 一次只用一個 STUN。呼叫端每次重試把清單輪一格：其中一家連不上時，下一次一定是另一家
      rc.iceServers.emplace_back("stun:" + config.stun.front());
    }

    impl->codec = codec;
    impl->audio_only = data_only;
    impl->pc = std::make_shared<rtc::PeerConnection>(rc);

    // 這些回呼可能在解構後才輪到：全部只抓自己的一份 events，不抓 this
    const auto ev = std::make_shared<rtc_events_t>(std::move(events));
    impl->pc->onLocalDescription([ev](const rtc::Description &d) {
      ev->offer(std::string {d});
    });
    impl->pc->onLocalCandidate([ev](const rtc::Candidate &c) {
      ev->candidate(c.candidate(), c.mid());
    });
    impl->pc->onStateChange([ev](rtc::PeerConnection::State s) {
      using state_e = rtc::PeerConnection::State;
      if (s == state_e::Connected) {
        ev->connected();
      } else if (s == state_e::Disconnected || s == state_e::Failed || s == state_e::Closed) {
        ev->failed();
      }
    });

    impl->pc->onIceStateChange([ev](rtc::PeerConnection::IceState s) {
      using state_e = rtc::PeerConnection::IceState;
      if (s == state_e::Connected || s == state_e::Completed) {
        ev->path();
      }
    });

    if (!data_only) {
      add_tracks(codec, ev);
    }
    add_channels(ev);
    impl->pc->setLocalDescription(rtc::Description::Type::Offer);
  }

  void rtc_peer_t::add_tracks(codec_e codec, const std::shared_ptr<rtc_events_t> &ev) {
    const uint32_t ssrc = random_u32() | 1;
    rtc::Description::Video media {"video", rtc::Description::Direction::SendOnly};
    int payload = 96;
    switch (codec) {
      case codec_e::h264:
        // 編碼器出的是 High，但有些瀏覽器只肯在 SDP 裡列 Constrained Baseline，實際上照樣解得了。三種都報，用它收的第一個。
        for (const char *profile : {"64001f", "42e01f", "4d001f"}) {
          media.addH264Codec(payload++, "profile-level-id=" + std::string {profile} + ";packetization-mode=1;level-asymmetry-allowed=1");
        }
        break;
      case codec_e::hevc:
        media.addH265Codec(payload);
        break;
      case codec_e::av1:
        media.addAV1Codec(payload);
        break;
    }
    media.addExtMap(rtc::Description::Entry::ExtMap {playout_delay_id, playout_delay_uri});
    media.addSSRC(ssrc, "viple", "viple", "video");
    impl->video = impl->pc->addTrack(media);
    impl->video->onMessage([](const rtc::binary &) {}, [](const std::string &) {});  // 不取走的話 RTCP 會一直堆在接收佇列

    impl->rtp = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "viple", 96, rtc::H264RtpPacketizer::ClockRate);
    // 函式庫的預設（1220）沒算擴充標頭與 SRTP 驗證碼，走 IPv6 時一包約 1304 位元組；VPN 與部分行動網路的 MTU 是 1280，
    // 大封包全部到不了，補送也一樣，關鍵幀永遠收不齊。照瀏覽器自己的做法，RTP 整包不超過 1200
    constexpr size_t max_fragment = 1200 - 12 - 8 - 16 - 4;  // RTP 標頭、擴充標頭、驗證碼、分段標頭
    std::shared_ptr<rtc::RtpPacketizer> packetizer;
    switch (codec) {
      case codec_e::h264:
        packetizer = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, impl->rtp, max_fragment);
        break;
      case codec_e::hevc:
        packetizer = std::make_shared<rtc::H265RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, impl->rtp, max_fragment);
        break;
      case codec_e::av1:
        packetizer = std::make_shared<rtc::AV1RtpPacketizer>(rtc::AV1RtpPacketizer::Packetization::TemporalUnit, impl->rtp, max_fragment);
        break;
    }
    packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(impl->rtp));
    packetizer->addToChain(std::make_shared<nack_counter_t>(rtc_nack_history_packets, impl->counters));
    packetizer->addToChain(std::make_shared<rtc::PliHandler>([ev] {
      ev->key_request();
    }));
    packetizer->addToChain(std::make_shared<report_watcher_t>(ssrc, [ev](rtc_report_t r) {
      ev->report(r);
    }));
    impl->pacer = std::make_shared<pacer_t>(impl->counters);
    packetizer->addToChain(impl->pacer);
    impl->video->setMediaHandler(packetizer);

    // §AUDIO-RTP 聲音也走 RTP：DataChannel（SCTP）掉封包或停一下就把視窗縮到幾個封包，10 ms 一包的聲音會越排越晚。實測
    // 掉 12%、一批 80 ms 時晚到 0.5 秒，掉 20% 時晚 5 秒。瀏覽器不播這條軌，頁面在解碼前把封包拿走，跟 WebSocket 來的一起放
    rtc::Description::Audio sound {"audio", rtc::Description::Direction::SendOnly};
    sound.addOpusCodec(sound_payload);
    impl->sound_ssrc = random_u32() | 1;
    // 名稱跟影像不一樣：同一個 stream 的聲音與影像，瀏覽器會為了對嘴讓影像等聲音
    sound.addSSRC(impl->sound_ssrc, "viple-sound", "viple-sound", "sound");
    impl->sound = impl->pc->addTrack(sound);
    impl->sound->onMessage([](const rtc::binary &) {}, [](const std::string &) {});
    const auto meter = std::make_shared<loss_meter_t>();
    impl->sound->setMediaHandler(std::make_shared<report_watcher_t>(impl->sound_ssrc, [meter, loss = impl->sound_loss](rtc_report_t r) {
      if (const int permille = meter->on_report(now_ms(), r.highest_seq, r.cumulative_lost)) {
        *loss = permille;
      }
    }));
  }

  void rtc_peer_t::add_channels(const std::shared_ptr<rtc_events_t> &ev) {
    rtc::DataChannelInit lossy;
    lossy.reliability.unordered = true;
    lossy.reliability.maxRetransmits = 0;
    impl->audio = impl->pc->createDataChannel("audio", lossy);
    impl->input = impl->pc->createDataChannel("input");
    impl->move = impl->pc->createDataChannel("move", lossy);
    if (impl->audio_only) {
      // 影像也可以走這條（不保序、不重傳，跟聲音一樣）；答覆沒帶 videoDc 就一直空著
      impl->video_dc_channel = impl->pc->createDataChannel("video", lossy);
      impl->video_dc_channel->onMessage([](const rtc::binary &) {}, [](const std::string &) {});
      impl->video_pacer = std::make_shared<dc_pacer_t>(impl->video_counters);
      impl->video_pacer->set_channel(impl->video_dc_channel);
    }
    for (const auto &channel : {impl->input, impl->move}) {
      channel->onMessage(
        [ev](const rtc::binary &b) {
          if (b.size() <= max_input_message) {
            const auto *p = reinterpret_cast<const uint8_t *>(b.data());
            ev->input({p, p + b.size()});
          } else {
            ev->input({});  // 空的一定會被判成無效，照樣計數
          }
        },
        [ev](const std::string &) {
          ev->input({});
        }
      );
    }
    impl->audio->onMessage([](const rtc::binary &) {}, [](const std::string &) {});
  }

  rtc_peer_t::~rtc_peer_t() {
    if (impl->pacer) {
      impl->pacer->stop();
    }
    if (impl->video_pacer) {
      impl->video_pacer->stop();
    }
    try {
      impl->pc->resetCallbacks();
      if (impl->video) {
        impl->video->resetCallbacks();
        impl->sound->resetCallbacks();
      }
      impl->audio->resetCallbacks();
      impl->input->resetCallbacks();
      impl->move->resetCallbacks();
      if (impl->video_dc_channel) {
        impl->video_dc_channel->resetCallbacks();
      }
      impl->pc->close();
    } catch (const std::exception &) {
      // 已經在關了
    }
  }

  bool rtc_peer_t::answer(const std::string &sdp, bool audio_only, bool video_dc) {
    if (impl->answered) {
      return true;
    }
    if (sdp.empty()) {
      return false;
    }
    try {
      const rtc::Description remote {sdp, rtc::Description::Type::Answer};
      bool accepted = false;
      for (int i = 0; impl->video && i < remote.mediaCount(); ++i) {
        const auto entry = remote.media(i);
        const auto *m = std::get_if<const rtc::Description::Media *>(&entry);
        if (!m || (*m)->mid() != "video" || (*m)->isRemoved()) {
          continue;
        }
        for (const int pt : (*m)->payloadTypes()) {
          if (pt >= 96 && pt <= 98 && !accepted) {
            impl->rtp->payloadType = static_cast<uint8_t>(pt);
            accepted = true;
          }
        }
        for (const int id : (*m)->extIds()) {
          if (const auto *ext = (*m)->extMap(id); ext && ext->uri == playout_delay_uri) {
            impl->rtp->playoutDelayId = static_cast<uint8_t>(id);
          }
        }
      }
      if (!rtc_answer_accepted(audio_only, accepted)) {
        return false;
      }
      impl->audio_only = rtc_answer_audio_only(audio_only, accepted);
      impl->video_dc_enabled = impl->video_dc_channel && rtc_answer_video_dc(video_dc, audio_only, accepted);
      impl->pc->setRemoteDescription(remote);
      impl->answered = true;
      for (auto &c : impl->pending) {
        impl->pc->addRemoteCandidate(c);
      }
      impl->pending.clear();
      return true;
    } catch (const std::exception &) {
      return false;
    }
  }

  bool rtc_peer_t::audio_only() const {
    return impl->audio_only;
  }

  bool rtc_peer_t::video_dc() const {
    return impl->video_dc_enabled;
  }

  bool rtc_peer_t::video_dc_open() const {
    try {
      return impl->video_dc_enabled && impl->video_dc_channel->isOpen();
    } catch (const std::exception &) {
      return false;
    }
  }

  size_t rtc_peer_t::video_dc_buffered() const {
    try {
      return impl->video_dc_channel ? impl->video_dc_channel->bufferedAmount() : 0;
    } catch (const std::exception &) {
      return 0;
    }
  }

  video_dc_counts_t rtc_peer_t::video_dc_counts() const {
    return {impl->video_counters->frames.load(), impl->video_counters->packets.load(), impl->video_counters->resent.load(),
            impl->video_counters->dropped.load(), impl->video_counters->missing.load()};
  }

  bool rtc_peer_t::send_video_dc(std::span<const uint8_t> packet, uint32_t frame, bool key) {
    if (!impl->video_dc_enabled) {
      return false;
    }
    try {
      if (!impl->video_dc_channel->isOpen() || !video_dc_can_send(impl->video_dc_channel->bufferedAmount())) {
        ++impl->video_counters->dropped;
        return false;
      }
    } catch (const std::exception &) {
      ++impl->video_counters->dropped;
      return false;
    }
    const auto pieces = split_video_dc(packet, frame, key, impl->video_seq);
    if (pieces.empty()) {
      ++impl->video_counters->dropped;
      return false;
    }
    std::vector<std::shared_ptr<const bytes_t>> shared;
    shared.reserve(pieces.size());
    size_t total = 0;
    for (const auto &p : pieces) {
      total += p.size();
    }
    if (impl->video_pacer->queued_bytes() + total > 1024 * 1024) {
      ++impl->video_counters->dropped;
      return false;
    }
    const auto now = now_ms();
    for (const auto &p : pieces) {
      impl->video_history.add(p, now);
      shared.push_back(std::make_shared<const bytes_t>(p));
    }
    if (!impl->video_pacer->enqueue(std::move(shared))) {
      ++impl->video_counters->dropped;
      return false;
    }
    ++impl->video_counters->frames;
    return true;
  }

  void rtc_peer_t::resend_video_dc(const std::vector<std::pair<uint32_t, uint16_t>> &requests) {
    if (!impl->video_dc_enabled || requests.empty()) {
      return;
    }
    uint64_t missing = 0;
    const auto pieces = impl->video_history.take(requests, now_ms(), missing);
    impl->video_counters->missing += missing;
    for (const auto &p : pieces) {
      impl->video_pacer->enqueue_resend(std::make_shared<const bytes_t>(p));
    }
  }

  void rtc_peer_t::candidate(const std::string &candidate, const std::string &mid) {
    if (candidate.empty() || candidate.size() > 512 || mid.size() > 64) {
      return;
    }
    try {
      rtc::Candidate c {candidate, mid};
      if (impl->answered) {
        impl->pc->addRemoteCandidate(std::move(c));
      } else if (impl->pending.size() < 64) {
        impl->pending.push_back(std::move(c));
      }
    } catch (const std::exception &) {
      log::print(log::debug, "[rtc] bad candidate ignored");
    }
  }

  bool rtc_peer_t::ready() const {
    if (impl->audio_only) {
      return impl->audio->isOpen();
    }
    return impl->video->isOpen() && impl->audio->isOpen();
  }

  rtc_counts_t rtc_peer_t::counts() const {
    return {impl->counters->sent, impl->counters->nacks, impl->counters->resent};
  }

  std::string rtc_peer_t::path() const {
    const auto kind = [](const rtc::Candidate &c) {
      const auto k = candidate_kind(c.candidate());
      return k.empty() ? std::string {"unknown"} : k;
    };
    try {
      rtc::Candidate local;
      rtc::Candidate remote;
      if (impl->pc->getSelectedCandidatePair(&local, &remote)) {
        return kind(local) + ">" + kind(remote);
      }
    } catch (const std::exception &) {
      // 正在關
    }
    return "none";
  }

  std::optional<uint16_t> rtc_peer_t::send_video(std::span<const uint8_t> bitstream, uint64_t pts_us) {
    if (!impl->video || !impl->video->isOpen()) {
      return std::nullopt;
    }
    try {
      const auto ts = rtp_time(pts_us);
      const auto before = impl->rtp->sequenceNumber;
      impl->video->sendFrame(reinterpret_cast<const std::byte *>(bitstream.data()), bitstream.size(), rtc::FrameInfo {ts});
      if (impl->rtp->sequenceNumber == before) {
        return std::nullopt;
      }
      return static_cast<uint16_t>(impl->rtp->sequenceNumber - 1);
    } catch (const std::exception &) {
      return std::nullopt;
    }
  }

  void rtc_peer_t::set_rate(int stream_kbps) {
    impl->stream_kbps = stream_kbps;
    if (impl->pacer) {
      impl->pacer->set_rate(stream_kbps);
    }
    if (impl->video_pacer) {
      impl->video_pacer->set_rate(stream_kbps);
    }
  }

  void rtc_peer_t::send_audio(std::span<const uint8_t> packet) {
    const auto now = now_ms();
    if (!impl->sound_since) {
      impl->sound_since = now;
    }
    if (const int permille = impl->sound_loss->exchange(0)) {
      impl->spare.on_loss(now, permille);
    }
    // 只有 DataChannel 聲音：不走 RTP；DataChannel 也帶前幾包的冗餘（audio_pack_t），頁面補得回單包遺失
    const bool rtp = !impl->audio_only && (impl->sound_proven || now - *impl->sound_since < sound_trial_ms);
    const bool dc = impl->audio_only || !impl->sound_proven;
    if (!rtp && !dc) {
      return;
    }
    // 兩條都送時只包一次，兩邊才帶同樣的序號與冗餘；先兩條都送，頁面照序號去重。
    // 它說 RTP 的收到了就停掉 DataChannel 的，一直沒說就停掉 RTP 的
    const auto body = impl->pack.pack(packet, impl->spare.count(now, impl->stream_kbps), now);
    if (rtp) {
      send_sound(body);
    }
    if (dc) {
      send_data(body, 16 * 1024);  // 可以排在一整份向量後面，不能因為它剛好在等就丟掉
    }
  }

  void rtc_peer_t::audio_arrived() {
    if (!std::exchange(impl->sound_proven, true)) {
      log::print(log::info, "[rtc] sound goes over RTP");
    }
  }

  void rtc_peer_t::send_sound(std::span<const uint8_t> body) {
    std::array<uint8_t, 12> header {0x80, sound_payload};
    const auto put = [&](size_t at, size_t bytes, uint32_t v) {
      for (size_t i = 0; i < bytes; ++i) {
        header[at + i] = static_cast<uint8_t>(v >> (8 * (bytes - 1 - i)));
      }
    };
    put(2, 2, impl->sound_seq++);
    put(4, 4, impl->sound_time);
    put(8, 4, impl->sound_ssrc);
    impl->sound_time += 480;
    try {
      if (impl->sound->isOpen()) {
        rtc::binary rtp;
        rtp.reserve(header.size() + body.size());
        for (const auto &part : {std::span<const uint8_t> {header}, body}) {
          const auto *p = reinterpret_cast<const std::byte *>(part.data());
          rtp.insert(rtp.end(), p, p + part.size());
        }
        impl->sound->send(std::move(rtp));
      }
    } catch (const std::exception &) {
      // 正在關
    }
  }

  void rtc_peer_t::send_motion(std::span<const uint8_t> packet) {
    // 聲音還走同一條 DataChannel（sound_proven 為 false）時，有任何東西在等就丟，聲音才不會排在向量後面；
    // 聲音已經改走 RTP 才放寬到約一張向量（<16 KB），短暫的排隊不必每一張都丟。
    send_data(packet, motion_dc_buffer_limit(impl->sound_proven));
  }

  void rtc_peer_t::send_data(std::span<const uint8_t> packet, size_t limit) {
    try {
      // 塞住時丟新的：舊的已經在 SCTP 裡收不回來，再加只會讓聲音越來越晚
      if (impl->audio->isOpen() && impl->audio->bufferedAmount() <= limit) {
        impl->audio->send(reinterpret_cast<const std::byte *>(packet.data()), packet.size());
      }
    } catch (const std::exception &) {
      // 正在關
    }
  }
}  // namespace gw
