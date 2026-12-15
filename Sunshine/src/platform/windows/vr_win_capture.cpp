/**
 * @file src/platform/windows/vr_win_capture.cpp
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）：VXR1 擷取 pipe 的 server（Windows 版 CaptureServer）。
 *
 * 宣告與事件語意在 src/platform/linux/vr_linux_capture.h（Linux 版的 socket 實作在 vr_linux_capture.cpp，純函式兩邊共用）。
 * 線上格式跟 Linux 完全一樣（InitMsg／FrameMsg／AckMsg），傳輸換成 tools/linux_vr/common/viple_vr_ipc_win32.h：
 *   - 名稱 \\.\pipe\viplestream-vr-<遊戲所在的工作階段>-cap（Options::abstract_name；空的就用 ipc_capture_name()）。
 *     只收主控台工作階段、主控台使用者的連線（ipc_game_identity，跟控制 pipe 同一組）。
 *   - InitMsg 帶三個 OPAQUE_WIN32 的 NT handle：runtime 送的是它行程裡的值（Pull），recv_msg 用對它行程的 PROCESS_DUP_HANDLE
 *     複製進 server。複製過來的 handle 放進 Event::fds，所有權跟 Linux 的 fd 一樣交給上層（匯入或 close_ring_fds）。
 *   - 每條連線一個讀取執行緒（Linux 是一條 poll 執行緒）。送 ack 不握著整體的鎖：每條連線有自己的送出鎖，
 *     斷線時在同一把鎖下關 pipe，ack 不會寫到已經關掉（甚至被重用）的 handle。
 *   - 停著的連線（角色衝突，見標頭）不讀它的訊息，只每 50 ms 看一次還連著沒有。
 */
// standard includes
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// local includes（先 include win32 傳輸：它要在 windows.h 之前定 WIN32_LEAN_AND_MEAN）
#include "tools/linux_vr/common/viple_vr_ipc.h"
#include "src/platform/linux/vr_linux_capture.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/vr_linux_log.h"

namespace platf::linux_vr {
  namespace ipc = viple_vr_ipc;

  struct CaptureServer::Impl {
    /// 一條連線的 pipe 與送出鎖。讀取執行緒與 release() 各握一份 shared_ptr；關 pipe 一律在 send_mu 下
    struct ConnIo {
      ipc::Conn conn;
      std::mutex send_mu;
      bool closed = false;  ///< 持有 send_mu

      void close() {
        std::lock_guard lk(send_mu);
        if (!closed) {
          closed = true;
          ipc::close_conn(conn);
        }
      }
    };

    struct Conn {
      std::shared_ptr<ConnIo> io;  ///< nullptr＝這個編號是空的
      SlotBook book;
      ConnRole role = ConnRole::None;
      uint32_t ring_id = 0;
      bool parked = false;
      uint64_t park_seq = 0;
      Event parked_ring;
      bool logged_reject = false;
      std::thread reader;  ///< 這個編號上一次（或這一次）的讀取執行緒；重用編號之前先 join
    };

    std::string name;
    std::string path;  ///< log 用：\\.\pipe\<name>
    std::string error;
    ipc::Listener listener;
    bool listening = false;
    Conn conns[kMaxConns];
    uint64_t park_counter = 0;
    uint32_t ring_counter = 0;
    bool stop = false;  ///< 持有 mu
    std::atomic<bool> quit {false};
    Stats stats;
    std::deque<Event> queue;
    mutable std::mutex mu;
    std::condition_variable cv;
    std::thread acceptor;

    void set_error(const std::string &text) {
      error = text;
      BOOST_LOG(::error) << "[VIPLE-VR-WINRT] " << text;
    }

    // 持有 mu：這個 slot 可以還（這個 epoch、正 Held、連線還在）就先記成還了並回傳這條連線（同一個 slot 不會送第二次 ack）；
    // 不行回 nullptr。送不出去＝連線已斷，讀取執行緒會收掉
    std::shared_ptr<ConnIo> take_release_locked(int conn, uint32_t epoch, uint32_t slot) {
      if (conn < 0 || conn >= kMaxConns) {
        ++stats.duplicate_releases;
        return nullptr;
      }
      Conn &c = conns[conn];
      if (!c.book.held(slot) || c.book.epoch() != epoch) {
        ++stats.duplicate_releases;
        return nullptr;
      }
      if (!c.io) {
        return nullptr;
      }
      c.book.release(epoch, slot);
      ++stats.acks;
      return c.io;
    }

    /// ack 不握 mu 送（send_msg 沒有逾時）：在途的 ack 最多 kSlots 則，pipe 的緩衝不會滿
    // §REVIEW-1215 SV-R018：不修——上面的假設對不讀 ack 又持續送幀的用戶端不成立（slot 在 take_release_locked 就已釋放），
    // pipe 緩衝寫滿後 release()、drop_conn 與 stop() 會一起卡到那個行程結束。要修得先在共用的 IPC 標頭給 send_msg 加逾時（別組的檔）；
    // 只改這裡的 drop_conn 順序 release() 照樣會卡，而且關閉順序要在 Windows VR 擷取上實跑才驗得了。
    static bool send_ack(const std::shared_ptr<ConnIo> &io, uint32_t epoch, uint32_t slot) {
      AckMsg ack {};
      ack.epoch = epoch;
      ack.slot = slot;
      std::lock_guard lk(io->send_mu);
      return !io->closed && ipc::send_msg(io->conn, &ack, sizeof(ack), nullptr, 0);
    }

    void drop_queue_locked() {
      for (Event &event : queue) {
        close_ring_fds(event);
      }
      queue.clear();
    }

    void drop_conn_queue_locked(int conn) {
      for (auto it = queue.begin(); it != queue.end();) {
        if (it->conn == conn) {
          close_ring_fds(*it);
          it = queue.erase(it);
        } else {
          ++it;
        }
      }
    }

    void push_locked(Event event) {
      queue.push_back(std::move(event));
      cv.notify_all();
    }

    bool conflicts_locked(int conn, ConnRole role) const {
      for (int i = 0; i < kMaxConns; ++i) {
        if (i == conn || !conns[i].io || conns[i].parked) {
          continue;
        }
        if (roles_conflict(role, conns[i].role)) {
          return true;
        }
      }
      return false;
    }

    static const char *role_name(ConnRole role) {
      switch (role) {
        case ConnRole::Sbs:
          return "sbs";
        case ConnRole::Left:
          return "left";
        case ConnRole::Right:
          return "right";
        default:
          return "none";
      }
    }

    void activate_locked(int conn, Event event) {
      Conn &c = conns[conn];
      c.book.reset(event.ring.msg.epoch);
      c.role = role_of(event.ring);
      c.parked = false;
      c.logged_reject = false;
      if (++ring_counter == 0) {
        ++ring_counter;
      }
      c.ring_id = ring_counter;
      drop_conn_queue_locked(conn);
      ++stats.inits;
      event.conn = conn;
      event.ring_id = c.ring_id;
      push_locked(std::move(event));
    }

    void promote_parked_locked() {
      while (true) {
        int best = -1;
        for (int i = 0; i < kMaxConns; ++i) {
          const Conn &c = conns[i];
          if (!c.io || !c.parked) {
            continue;
          }
          if (conflicts_locked(i, role_of(c.parked_ring.ring))) {
            continue;
          }
          if (best < 0 || c.park_seq < conns[best].park_seq) {
            best = i;
          }
        }
        if (best < 0) {
          return;
        }
        BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture conn=" << best << " resumes (the conflicting capture left)";
        Event event = std::move(conns[best].parked_ring);
        conns[best].parked_ring = Event {};
        activate_locked(best, std::move(event));
      }
    }

    void close_all(ipc::PlatformHandle *hs, int n) {
      for (int i = 0; i < n; ++i) {
        ipc::close_handle(hs[i]);
      }
    }

    void handle_init(int conn, const uint8_t *bytes, size_t size, ipc::PlatformHandle *hs, int nh) {
      ParsedInit parsed = parse_init_message(bytes, size);
      if (!parsed.ok || nh != kSlots) {
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] rejected init: " << (parsed.ok ? "handle count" : parsed.error) << " handles=" << nh;
        close_all(hs, nh);
        return;
      }
      Event event;
      event.kind = Kind::Ring;
      event.conn = conn;
      event.ring = std::move(parsed);
      for (int i = 0; i < kSlots; ++i) {
        event.fds[i] = hs[i];
      }
      const char *source = event.ring.source == CaptureSource::PresentLayer ? "present-layer" : "openxr";
      const char *layout = event.ring.layout == CaptureLayout::SeparateEyes ? "separate" : "sbs";
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] ring epoch=" << event.ring.msg.epoch << " " << event.ring.msg.width << "x" << event.ring.msg.height
                      << " eye=" << event.ring.msg.eye_width << " format=" << event.ring.msg.vk_format << " source=" << source << " layout=" << layout
                      << (event.ring.layout == CaptureLayout::SeparateEyes ? (event.ring.right_eye ? " which=right" : " which=left") : "")
                      << " version=" << event.ring.version << " pid=" << event.ring.msg.pid << " conn=" << conn;
      std::lock_guard lock(mu);
      Conn &c = conns[conn];
      const ConnRole role = role_of(event.ring);
      if (conflicts_locked(conn, role)) {
        if (c.role != ConnRole::None) {
          c.book.reset(0);
          c.role = ConnRole::None;
          c.ring_id = 0;
          drop_conn_queue_locked(conn);
          Event gone;
          gone.kind = Kind::Disconnected;
          gone.conn = conn;
          push_locked(std::move(gone));
        }
        close_ring_fds(c.parked_ring);
        c.parked = true;
        c.park_seq = ++park_counter;
        c.parked_ring = std::move(event);
        ++stats.parked;
        BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture conn=" << conn << " role=" << role_name(role) << " conflicts with a live capture; waiting until that one leaves";
        promote_parked_locked();
        return;
      }
      const bool role_changed = c.role != ConnRole::None && c.role != role;
      activate_locked(conn, std::move(event));
      if (role_changed) {
        promote_parked_locked();
      }
    }

    void handle_frame(int conn, const uint8_t *bytes, size_t size) {
      ParsedFrame parsed = parse_frame_message(bytes, size);
      if (!parsed.ok) {
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] rejected frame: " << parsed.error;
        return;
      }
      std::lock_guard lock(mu);
      Conn &c = conns[conn];
      // §REVIEW-1215 R018：SlotBook 預設 epoch=0、slot 全空，還沒送有效 InitMsg（role=None、ring_id=0）的連線
      // 送 epoch 0 的 FrameMsg 會通過 on_frame 並產生 ring_id=0 的 Frame 事件；與 Linux 端 R009 一樣先擋掉
      if (c.role == ConnRole::None || c.ring_id == 0 || !c.book.on_frame(parsed.msg.epoch, parsed.msg.slot)) {
        ++stats.rejected_frames;
        if (!c.logged_reject) {
          c.logged_reject = true;
          BOOST_LOG(info) << "[VIPLE-VR-WINRT] frame rejected epoch=" << parsed.msg.epoch << " slot=" << parsed.msg.slot
                          << " (no init, held, wrong epoch, or slot out of range); ack not sent";
        }
        return;
      }
      ++stats.frames;
      note_capture_any();  // §VR-COMPAT：相容性階梯看「接上之後有沒有幀」
      Event event;
      event.kind = Kind::Frame;
      event.conn = conn;
      event.ring_id = c.ring_id;
      event.frame = parsed.msg;
      push_locked(std::move(event));
    }

    void drop_conn(int conn, const std::shared_ptr<ConnIo> &io) {
      bool announce = false;
      {
        std::lock_guard lock(mu);
        Conn &c = conns[conn];
        if (c.io != io) {
          return;  // 已經收過（stop() 或別的路徑）
        }
        io->close();
        c.io.reset();
        c.book.reset(0);
        c.role = ConnRole::None;
        c.ring_id = 0;
        announce = !c.parked;
        close_ring_fds(c.parked_ring);
        c.parked_ring = Event {};
        c.parked = false;
        ++stats.disconnects;
        if (announce) {
          Event event;
          event.kind = Kind::Disconnected;
          event.conn = conn;
          push_locked(std::move(event));
        }
        promote_parked_locked();
      }
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture client disconnected conn=" << conn << (announce ? "" : " (while waiting)");
    }

    // 讀取執行緒：一則一則收，直到斷線或 stop
    void reader_main(int conn, std::shared_ptr<ConnIo> io) {
      std::vector<uint8_t> buf(512);
      while (!quit.load()) {
        bool parked = false;
        {
          std::lock_guard lock(mu);
          if (conns[conn].io != io) {
            return;
          }
          parked = conns[conn].parked;
        }
        if (parked) {
          // 停著：訊息留在 pipe 裡，只看對方還在不在
          DWORD avail = 0;
          if (!PeekNamedPipe(io->conn.pipe, nullptr, 0, nullptr, &avail, nullptr)) {
            drop_conn(conn, io);
            return;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          continue;
        }
        ipc::PlatformHandle hs[ipc::kMaxHandles];
        int nh = 0;
        const std::ptrdiff_t n = ipc::recv_msg(io->conn, buf.data(), buf.size(), hs, ipc::kMaxHandles, &nh, 100);
        if (n < 0) {
          const DWORD e = GetLastError();
          close_all(hs, nh);
          if (e == ERROR_TIMEOUT) {
            continue;
          }
          if (e == ERROR_MORE_DATA || e == ERROR_INVALID_DATA) {
            BOOST_LOG(warning) << "[VIPLE-VR-WINRT] capture conn=" << conn << " sent a malformed message (" << ipc::win32_error_str(e) << "); dropped it";
            continue;
          }
          if (!quit.load()) {
            BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture conn=" << conn << " read failed: " << ipc::win32_error_str(e);
          }
          drop_conn(conn, io);
          return;
        }
        if (n == 0) {
          close_all(hs, nh);
          drop_conn(conn, io);
          return;
        }
        const uint8_t *bytes = buf.data();
        const size_t size = static_cast<size_t>(n);
        uint32_t magic = 0;
        if (size >= sizeof(uint32_t)) {
          std::memcpy(&magic, bytes, sizeof(magic));
        }
        if (size >= sizeof(InitMsg) && magic == kProtoMagic) {
          handle_init(conn, bytes, size, hs, nh);
          continue;
        }
        close_all(hs, nh);
        if (size == sizeof(FrameMsg)) {
          handle_frame(conn, bytes, size);
          continue;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] unrecognized capture message size=" << size << " conn=" << conn;
        drop_conn(conn, io);
        return;
      }
    }

    void acceptor_main() {
      while (!quit.load()) {
        int index = -1;
        {
          std::lock_guard lock(mu);
          for (int i = 0; i < kMaxConns; ++i) {
            if (!conns[i].io) {
              index = i;
              break;
            }
          }
        }
        if (index < 0) {
          // 四個編號都在用：新的連線留在 pipe 上等（跟 Linux 留在 listen 佇列一樣）
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          continue;
        }
        ipc::Conn c;
        std::string e;
        if (!ipc::accept_pipe(listener, c, 200, &e)) {
          if (GetLastError() != ERROR_TIMEOUT && !quit.load()) {
            BOOST_LOG(warning) << "[VIPLE-VR-WINRT] capture accept: " << e;
            {
              std::lock_guard lock(mu);
              ++stats.rejected_uid;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
          }
          continue;
        }
        // 這個編號上一次的讀取執行緒已經收完（io 清掉才會空出來）：先 join（不握 mu，它收尾時要拿 mu）
        if (conns[index].reader.joinable()) {
          conns[index].reader.join();
        }
        auto io = std::make_shared<ConnIo>();
        io->conn = c;
        {
          std::lock_guard lock(mu);
          if (stop) {
            io->close();
            return;
          }
          Conn fresh;
          conns[index].io = io;
          conns[index].book = fresh.book;
          conns[index].role = ConnRole::None;
          conns[index].ring_id = 0;
          conns[index].parked = false;
          conns[index].park_seq = 0;
          conns[index].parked_ring = Event {};
          conns[index].logged_reject = false;
          ++stats.connects;
        }
        BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture client connected conn=" << index << " pid=" << c.peer_pid << " session=" << c.peer_session << " via " << path;
        conns[index].reader = std::thread([this, index, io] {
          reader_main(index, io);
        });
      }
    }
  };

  CaptureServer::CaptureServer():
      impl_(new Impl) {
  }

  CaptureServer::~CaptureServer() {
    stop();
    delete impl_;
    impl_ = nullptr;
  }

  bool CaptureServer::start(const Options &options) {
    if (impl_->acceptor.joinable()) {
      impl_->set_error("capture server already started");
      return false;
    }
    impl_->error.clear();
    impl_->stop = false;
    impl_->quit = false;
    impl_->stats = {};
    impl_->name = options.abstract_name.empty() ? ipc_capture_name() : options.abstract_name;
    impl_->path = "\\\\.\\pipe\\" + impl_->name;
    std::wstring sid;
    uint32_t session = 0;
    std::string why;
    if (!ipc_game_identity(&sid, &session, &why)) {
      impl_->set_error("capture pipe: " + why);
      return false;
    }
    std::string e;
    if (!ipc::listen_pipe(impl_->name, sid, session, impl_->listener, &e)) {
      impl_->set_error("capture pipe " + impl_->path + ": " + e);
      return false;
    }
    impl_->listening = true;
    impl_->acceptor = std::thread([this] {
      impl_->acceptor_main();
    });
    BOOST_LOG(info) << "[VIPLE-VR-WINRT] capture listening " << impl_->path << " (session " << session << ")";
    return true;
  }

  void CaptureServer::stop() {
    if (impl_ == nullptr) {
      return;
    }
    {
      std::lock_guard lock(impl_->mu);
      impl_->stop = true;
    }
    impl_->quit = true;
    impl_->cv.notify_all();
    if (impl_->acceptor.joinable()) {
      impl_->acceptor.join();
    }
    for (Impl::Conn &conn : impl_->conns) {
      if (conn.reader.joinable()) {
        conn.reader.join();
      }
    }
    std::lock_guard lock(impl_->mu);
    impl_->drop_queue_locked();
    for (Impl::Conn &conn : impl_->conns) {
      if (conn.io) {
        conn.io->close();
        conn.io.reset();
      }
      close_ring_fds(conn.parked_ring);
      conn.parked_ring = Event {};
      conn.parked = false;
      conn.role = ConnRole::None;
      conn.ring_id = 0;
      conn.book.reset(0);
    }
    if (impl_->listening) {
      ipc::close_listener(impl_->listener);
      impl_->listening = false;
    }
  }

  bool CaptureServer::wait_event(Event &event, std::chrono::milliseconds timeout) {
    std::unique_lock lock(impl_->mu);
    const bool ready = impl_->cv.wait_for(lock, timeout, [this] {
      return impl_->stop || !impl_->queue.empty();
    });
    if (!ready || impl_->queue.empty()) {
      return false;
    }
    event = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    return true;
  }

  bool CaptureServer::release(uint32_t epoch, uint32_t slot) {
    return release(0, epoch, slot);
  }

  bool CaptureServer::release(int conn, uint32_t epoch, uint32_t slot) {
    std::shared_ptr<Impl::ConnIo> io;
    {
      std::lock_guard lock(impl_->mu);
      io = impl_->take_release_locked(conn, epoch, slot);
    }
    return io && Impl::send_ack(io, epoch, slot);
  }

  bool CaptureServer::release(int conn, uint32_t ring_id, uint32_t epoch, uint32_t slot) {
    std::shared_ptr<Impl::ConnIo> io;
    {
      std::lock_guard lock(impl_->mu);
      if (conn < 0 || conn >= kMaxConns || ring_id == 0 || impl_->conns[conn].ring_id != ring_id) {
        ++impl_->stats.stale_releases;
        return false;
      }
      io = impl_->take_release_locked(conn, epoch, slot);
    }
    return io && Impl::send_ack(io, epoch, slot);
  }

  CaptureServer::Stats CaptureServer::stats() const {
    std::lock_guard lock(impl_->mu);
    return impl_->stats;
  }

  const std::string &CaptureServer::socket_path() const {
    return impl_->path;
  }

  const std::string &CaptureServer::abstract_name() const {
    return impl_->name;
  }

  std::string CaptureServer::last_error() const {
    std::lock_guard lock(impl_->mu);
    return impl_->error;
  }

}  // namespace platf::linux_vr
