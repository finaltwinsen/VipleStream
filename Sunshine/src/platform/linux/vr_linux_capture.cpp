/**
 * @file src/platform/linux/vr_linux_capture.cpp
 * @brief capture.sock 的 server：收 InitMsg／FrameMsg、管每條連線的三個 slot、回 AckMsg。
 */
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include "src/platform/linux/vr_linux_capture.h"

#include "src/platform/linux/vr_linux_log.h"
#if !defined(_WIN32)
  #include "src/platform/linux/vr_linux_ipc.h"  // §VR-COMPAT：note_capture_any
  #include "tools/linux_vr/common/viple_vr_ipc.h"
#endif

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// platform includes
#if !defined(_WIN32)
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <sys/un.h>
  #include <unistd.h>
#endif

// §VR-WIN-RUNTIME（異色瞳 Windows M1）：這份在 Windows 也編，但只用到上半段的純函式（parse_init_message、parse_frame_message、
// SlotBook、close_ring_fds）；socket 那一半（CaptureServer 的本體）只在 Linux，Windows 的 named pipe 版在
// src/platform/windows/vr_win_capture.cpp（同一個標頭、同一組事件語意）。
namespace platf::linux_vr {
#if !defined(_WIN32)
  namespace {
    std::string errno_text(const char *what) {
      return std::string(what) + ": " + std::strerror(errno);
    }

    bool mkdir_one(const std::string &path) {
      if (path.empty() || path == "/") {
        return true;
      }
      if (::mkdir(path.c_str(), 0700) == 0) {
        return true;
      }
      if (errno != EEXIST) {
        return false;
      }
      // §REVIEW-1213 M9：已存在的目錄原本直接接受。目錄若是別的帳號建的（或別人可寫），對方可以把裡面的 socket 換掉，
      // 讓 runtime 連到他的 socket、把每幀的記憶體 fd 交出去。只收：真的目錄（不是 symlink）、屬於自己或 root、
      // 群組與其他人都不能寫。
      struct stat st {};
      if (::lstat(path.c_str(), &st) != 0) {
        return false;
      }
      if (!S_ISDIR(st.st_mode) || (st.st_uid != ::geteuid() && st.st_uid != 0) || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        errno = EPERM;
        return false;
      }
      return true;
    }
  }  // namespace
#endif

  ParsedInit parse_init_message(const void *bytes, size_t size) {
    ParsedInit parsed;
    if (bytes == nullptr) {
      parsed.error = "null init";
      return parsed;
    }
    if (size < sizeof(InitMsg)) {
      parsed.error = "init shorter than 72 bytes";
      return parsed;
    }
    InitMsg msg {};
    std::memcpy(&msg, bytes, sizeof(msg));
    if (msg.magic != kProtoMagic) {
      parsed.error = "init magic mismatch";
      return parsed;
    }
    if (msg.width == 0 || msg.height == 0 || msg.width > 16384 || msg.height > 16384) {
      parsed.error = "init dimensions out of range";
      return parsed;
    }
    if (msg.eye_width > msg.width) {
      parsed.error = "eye_width larger than width";
      return parsed;
    }

    parsed.version = msg.reserved & kReservedVersionMask;
    parsed.right_eye = false;
    parsed.eyes_swapped = false;
    parsed.source_recognized = true;
    parsed.layout_recognized = true;
    if (parsed.version == 0) {
      // 既有 runtime 把 reserved 填 0。高位即使有垃圾也不採信，避免舊程式被誤判成 present layer。
      parsed.source = CaptureSource::OpenxrRuntime;
      parsed.layout = CaptureLayout::Sbs;
    } else {
      const uint32_t source_raw = (msg.reserved >> kReservedSourceShift) & 0xfu;
      const uint32_t layout_raw = (msg.reserved >> kReservedLayoutShift) & 0xfu;
      parsed.right_eye = (msg.reserved & kReservedEyeBit) != 0;
      if (source_raw == static_cast<uint32_t>(CaptureSource::PresentLayer)) {
        parsed.source = CaptureSource::PresentLayer;
      } else if (source_raw == static_cast<uint32_t>(CaptureSource::OpenxrRuntime)) {
        parsed.source = CaptureSource::OpenxrRuntime;
      } else {
        parsed.source = CaptureSource::OpenxrRuntime;
        parsed.source_recognized = false;
      }
      if (layout_raw == static_cast<uint32_t>(CaptureLayout::SeparateEyes)) {
        parsed.layout = CaptureLayout::SeparateEyes;
      } else if (layout_raw == static_cast<uint32_t>(CaptureLayout::Sbs)) {
        parsed.layout = CaptureLayout::Sbs;
      } else {
        parsed.layout = CaptureLayout::Sbs;
        parsed.layout_recognized = false;
      }
      parsed.eyes_swapped = parsed.layout == CaptureLayout::SeparateEyes && (msg.reserved & kReservedSwappedBit) != 0;
    }

    parsed.bgr = msg.vk_format == kVkFormatB8G8R8A8Unorm;
    parsed.split = make_eye_split(parsed.layout, parsed.right_eye, msg.width, msg.eye_width);
    parsed.msg = msg;
    parsed.ok = true;
    return parsed;
  }

  ParsedFrame parse_frame_message(const void *bytes, size_t size) {
    ParsedFrame parsed;
    if (bytes == nullptr) {
      parsed.error = "null frame";
      return parsed;
    }
    if (size != sizeof(FrameMsg)) {
      parsed.error = "frame size is not 40 bytes";
      return parsed;
    }
    std::memcpy(&parsed.msg, bytes, sizeof(parsed.msg));
    parsed.ok = true;
    return parsed;
  }

  std::string default_capture_socket_path() {
    const char *xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg != nullptr && xdg[0] != '\0') {
      return std::string(xdg) + "/" + kSocketDir + "/" + kSocketName;
    }
#if !defined(_WIN32)
    // §REVIEW-1213 M9：沒有 XDG_RUNTIME_DIR（KMS 用的系統服務）時原本是大家共用的 /tmp/viple-vr，別的帳號可以先佔住。
    // 改成每個 uid 一個目錄（runtime 的 viple_xr_capture_link.h 用同樣的規則），start() 的 mkdir_one 再核對擁有者與權限。
    return std::string("/tmp/") + kSocketDir + "-" + std::to_string((unsigned long) ::getuid()) + "/" + kSocketName;
#else
    return std::string("/tmp/") + kSocketDir + "/" + kSocketName;
#endif
  }

  void SlotBook::reset(uint32_t epoch) {
    epoch_ = epoch;
    for (bool &slot : held_) {
      slot = false;
    }
  }

  uint32_t SlotBook::epoch() const {
    return epoch_;
  }

  bool SlotBook::held(uint32_t slot) const {
    return slot < static_cast<uint32_t>(kSlots) && held_[slot];
  }

  int SlotBook::held_count() const {
    int count = 0;
    for (bool slot : held_) {
      if (slot) {
        ++count;
      }
    }
    return count;
  }

  bool SlotBook::on_frame(uint32_t epoch, uint32_t slot) {
    if (epoch != epoch_ || slot >= static_cast<uint32_t>(kSlots) || held_[slot]) {
      return false;
    }
    held_[slot] = true;
    return true;
  }

  bool SlotBook::release(uint32_t epoch, uint32_t slot) {
    if (epoch != epoch_ || slot >= static_cast<uint32_t>(kSlots) || !held_[slot]) {
      return false;
    }
    held_[slot] = false;
    return true;
  }

  void close_ring_fds(CaptureServer::Event &event) {
    if (event.kind != CaptureServer::Kind::Ring) {
      return;
    }
    for (os_handle_t &fd : event.fds) {
      close_os_handle(fd);
    }
  }

#if !defined(_WIN32)
  struct CaptureServer::Impl {
    struct Conn {
      int fd = -1;
      SlotBook book;
      ConnRole role = ConnRole::None;
      uint32_t ring_id = 0;  ///< 目前生效的環的流水號；0＝沒有
      bool parked = false;  ///< InitMsg 的角色跟別條衝突，停著等；這段期間不讀它的 socket
      uint64_t park_seq = 0;  ///< 停著的先後順序（先到的先放行）
      Event parked_ring;  ///< 停著時留下的 Ring 事件（fd 由這裡持有）
      bool logged_reject = false;
    };

    std::string path;
    /// 這個 server 真的把 socket 綁在 path 上了（listen 成功）。stop() 只在這時才刪 path：路徑可以由設定指定
    /// （vr_linux_capture_socket），指到一個既有的普通檔時 start() 會拒絕，結束時不能把別人的檔刪掉。
    bool bound = false;
    std::string error;
    int listen_fd = -1;
    int abstract_fd = -1;  ///< §VR-IPC：abstract 名稱上的 listen（-1＝沒有）
    std::string abstract_name;
    Conn conns[kMaxConns];
    uint64_t park_counter = 0;
    uint32_t ring_counter = 0;
    bool stop = false;
    Stats stats;
    std::deque<Event> queue;
    mutable std::mutex mu;
    std::condition_variable cv;
    std::thread thread;

    void set_error(const std::string &text) {
      error = text;
      // 成員 error 會蓋掉 logging.h 的全域 logger。
      BOOST_LOG(::error) << "[VIPLE-VR-LINUX] " << text;
    }

    void drop_queue_locked() {
      for (Event &event : queue) {
        close_ring_fds(event);
      }
      queue.clear();
    }

    // 只清這條連線排著的事件。別條連線的幀還要給上層看。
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

    // 把 SCM_RIGHTS 收進來。呼叫端擁有回傳的 fd，失敗時已全部 close。
    bool recv_message(int fd, std::vector<uint8_t> &payload, std::vector<int> &fds) {
      payload.assign(256, 0);
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 8)] {};
      iovec iov {};
      iov.iov_base = payload.data();
      iov.iov_len = payload.size();
      msghdr msg {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = control;
      msg.msg_controllen = sizeof(control);
      const ssize_t n = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
      if (n < 0) {
        if (errno == EINTR) {
          payload.clear();
          return true;
        }
        return false;
      }
      if (n == 0) {
        return false;
      }
      payload.resize(static_cast<size_t>(n));
      for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
          continue;
        }
        const size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
        const size_t count = bytes / sizeof(int);
        auto *raw = reinterpret_cast<int *>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < count; ++i) {
          fds.push_back(raw[i]);
        }
      }
      if ((msg.msg_flags & MSG_CTRUNC) != 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] SCM_RIGHTS truncated";
      }
      return true;
    }

    void close_all(std::vector<int> &fds) {
      for (int fd : fds) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
      fds.clear();
    }

    // 跟別條「作用中」（有角色、沒停著）的連線衝突嗎
    bool conflicts_locked(int conn, ConnRole role) const {
      for (int i = 0; i < kMaxConns; ++i) {
        if (i == conn || conns[i].fd < 0 || conns[i].parked) {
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

    // 讓這條連線的 Ring 生效：換 epoch、清掉它排著的舊事件、把 Ring 交給上層。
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

    // 有連線離開或換了角色之後：停著的連線照先後順序看能不能放行。
    void promote_parked_locked() {
      while (true) {
        int best = -1;
        for (int i = 0; i < kMaxConns; ++i) {
          const Conn &c = conns[i];
          if (c.fd < 0 || !c.parked) {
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
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] conn=" << best << " resumes (the conflicting capture left)";
        Event event = std::move(conns[best].parked_ring);
        conns[best].parked_ring = Event {};
        activate_locked(best, std::move(event));
      }
    }

    void handle_init(int conn, const uint8_t *bytes, size_t size, std::vector<int> fds) {
      ParsedInit parsed = parse_init_message(bytes, size);
      if (!parsed.ok || static_cast<int>(fds.size()) != kSlots) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] rejected init: " << (parsed.ok ? "fd count" : parsed.error)
                           << " fds=" << fds.size();
        close_all(fds);
        return;
      }
      Event event;
      event.kind = Kind::Ring;
      event.conn = conn;
      event.ring = std::move(parsed);
      for (int i = 0; i < kSlots; ++i) {
        event.fds[i] = fds[static_cast<size_t>(i)];
      }
      const char *source = event.ring.source == CaptureSource::PresentLayer ? "present-layer" : "openxr";
      const char *layout = event.ring.layout == CaptureLayout::SeparateEyes ? "separate" : "sbs";
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] ring epoch=" << event.ring.msg.epoch
                      << " " << event.ring.msg.width << "x" << event.ring.msg.height
                      << " eye=" << event.ring.msg.eye_width
                      << " format=" << event.ring.msg.vk_format
                      << " source=" << source
                      << " layout=" << layout
                      << (event.ring.layout == CaptureLayout::SeparateEyes ? (event.ring.right_eye ? " which=right" : " which=left") : "")
                      << " version=" << event.ring.version
                      << " pid=" << event.ring.msg.pid
                      << " conn=" << conn
                      << (size > sizeof(InitMsg) ? " extra_bytes=" : "")
                      << (size > sizeof(InitMsg) ? std::to_string(size - sizeof(InitMsg)) : std::string());
      std::lock_guard lock(mu);
      Conn &c = conns[conn];
      const ConnRole role = role_of(event.ring);
      if (conflicts_locked(conn, role)) {
        // 這條連線原本有作用中的環（同一條連線重送 InitMsg 換了角色）：舊的環作廢，先告訴上層。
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
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] conn=" << conn << " role=" << role_name(role)
                        << " conflicts with a live capture; waiting until that one leaves";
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
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] rejected frame: " << parsed.error;
        return;
      }
      std::lock_guard lock(mu);
      Conn &c = conns[conn];
      // §REVIEW-1215 R009：SlotBook 預設 epoch=0、slot 全空，還沒送有效 InitMsg（role=None、ring_id=0）的連線
      // 可以拿 epoch=0 的 FrameMsg 佔住 slot；先確認這條連線已有生效中的擷取環。
      if (c.role == ConnRole::None || c.ring_id == 0 || !c.book.on_frame(parsed.msg.epoch, parsed.msg.slot)) {
        ++stats.rejected_frames;
        if (!c.logged_reject) {
          c.logged_reject = true;
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] frame rejected epoch=" << parsed.msg.epoch
                          << " slot=" << parsed.msg.slot
                          << " (no active ring, held, wrong epoch, or slot out of range); ack not sent";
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

    // 讀一則訊息。回 false＝這條連線該收掉。
    bool read_one(int conn, int fd) {
      std::vector<uint8_t> payload;
      std::vector<int> fds;
      if (!recv_message(fd, payload, fds)) {
        close_all(fds);
        return false;
      }
      if (payload.empty()) {
        close_all(fds);
        return true;  // EINTR
      }
      const uint8_t *bytes = payload.data();
      const size_t size = payload.size();
      uint32_t magic = 0;
      if (size >= sizeof(uint32_t)) {
        std::memcpy(&magic, bytes, sizeof(magic));
      }
      if (size >= sizeof(InitMsg) && magic == kProtoMagic) {
        handle_init(conn, bytes, size, std::move(fds));
        return true;
      }
      close_all(fds);
      if (size == sizeof(FrameMsg)) {
        handle_frame(conn, bytes, size);
        return true;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-LINUX] unrecognized message size=" << size;
      return false;
    }

    void drop_conn(int conn) {
      bool announce = false;
      {
        std::lock_guard lock(mu);
        Conn &c = conns[conn];
        if (c.fd < 0) {
          return;
        }
        ::close(c.fd);
        c.fd = -1;
        // 已排隊的 Frame／Ring 留給上層看完。book 先清掉，晚到的 release 不會再對這條已關的 socket 送 ack。
        c.book.reset(0);
        c.role = ConnRole::None;
        c.ring_id = 0;
        // 停著的連線上層從來沒看過，不產生事件。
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
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] client disconnected" << (announce ? "" : " (while waiting)");
    }

    bool release_locked(int conn, uint32_t epoch, uint32_t slot) {
      if (conn < 0 || conn >= kMaxConns) {
        ++stats.duplicate_releases;
        return false;
      }
      Conn &c = conns[conn];
      if (!c.book.held(slot) || c.book.epoch() != epoch) {
        ++stats.duplicate_releases;
        return false;
      }
      if (c.fd < 0) {
        return false;
      }
      AckMsg ack {};
      ack.epoch = epoch;
      ack.slot = slot;
      const ssize_t n = ::send(c.fd, &ack, sizeof(ack), MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n != static_cast<ssize_t>(sizeof(ack))) {
        return false;
      }
      c.book.release(epoch, slot);
      ++stats.acks;
      return true;
    }

    void thread_main() {
      while (true) {
        pollfd pfds[kMaxConns + 2] {};
        int owner[kMaxConns + 2] {};
        bool parked[kMaxConns + 2] {};
        int count = 0;
        {
          std::lock_guard lock(mu);
          if (stop) {
            return;
          }
          bool have_free = false;
          for (int i = 0; i < kMaxConns; ++i) {
            if (conns[i].fd < 0) {
              have_free = true;
              continue;
            }
            pfds[count].fd = conns[i].fd;
            // 停著的連線不讀資料，只看它是不是斷了。
            pfds[count].events = conns[i].parked ? 0 : POLLIN;
            owner[count] = i;
            parked[count] = conns[i].parked;
            ++count;
          }
          if (have_free) {
            pfds[count].fd = listen_fd;
            pfds[count].events = POLLIN;
            owner[count] = -1;
            ++count;
            if (abstract_fd >= 0) {
              pfds[count].fd = abstract_fd;
              pfds[count].events = POLLIN;
              owner[count] = -2;
              ++count;
            }
          }
        }
        const int polled = ::poll(pfds, static_cast<nfds_t>(count), 200);
        if (polled < 0) {
          if (errno == EINTR) {
            continue;
          }
          return;
        }
        if (polled == 0) {
          continue;
        }
        for (int k = 0; k < count; ++k) {
          const short revents = pfds[k].revents;
          if (revents == 0) {
            continue;
          }
          if (owner[k] < 0) {
            const bool from_abstract = owner[k] == -2;
            const int client = ::accept4(from_abstract ? abstract_fd : listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) {
              if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) {
                continue;
              }
              std::lock_guard lock(mu);
              if (!stop) {
                set_error(errno_text("accept"));
              }
              return;
            }
            // §REVIEW-1213 M9：路徑式也核對（原本只有 abstract 才核對，路徑式只靠 socket 檔的 0600）
            {
              // abstract socket 沒有檔案權限：別的帳號也連得到，只收同一個 uid
              pid_t peer_pid = 0;
              const uid_t peer = viple_vr_ipc::peer_uid(client, &peer_pid);
              if (peer != ::getuid()) {
                ::close(client);
                {
                  std::lock_guard lock(mu);
                  ++stats.rejected_uid;
                }
                BOOST_LOG(warning) << "[VIPLE-VR-LINUX] rejected capture connection from uid=" << (long) (int) peer << " pid=" << peer_pid;
                continue;
              }
            }
            int index = -1;
            {
              std::lock_guard lock(mu);
              if (stop) {
                ::close(client);
                return;
              }
              for (int i = 0; i < kMaxConns; ++i) {
                if (conns[i].fd < 0) {
                  index = i;
                  break;
                }
              }
              if (index >= 0) {
                conns[index] = Conn {};
                conns[index].fd = client;
                ++stats.connects;
              }
            }
            if (index < 0) {
              ::close(client);
              continue;
            }
            BOOST_LOG(info) << "[VIPLE-VR-LINUX] client connected" << (index > 0 ? " conn=" + std::to_string(index) : std::string())
                            << (from_abstract ? " via=@" + abstract_name : std::string());
            continue;
          }
          const int conn = owner[k];
          if (parked[k]) {
            if ((revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
              drop_conn(conn);
            }
            continue;
          }
          if ((revents & (POLLERR | POLLNVAL)) != 0) {
            drop_conn(conn);
            continue;
          }
          if ((revents & (POLLIN | POLLHUP)) == 0) {
            continue;
          }
          if (!read_one(conn, pfds[k].fd)) {
            drop_conn(conn);
          }
        }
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
    if (impl_->thread.joinable()) {
      impl_->set_error("capture server already started");
      return false;
    }
    impl_->path = options.socket_path.empty() ? default_capture_socket_path() : options.socket_path;
    impl_->error.clear();
    impl_->stop = false;
    for (Impl::Conn &conn : impl_->conns) {
      conn = Impl::Conn {};
    }
    impl_->stats = {};

    const auto slash = impl_->path.rfind('/');
    if (slash == std::string::npos || slash == 0) {
      impl_->set_error("socket path has no directory");
      return false;
    }
    const std::string dir = impl_->path.substr(0, slash);
    if (!mkdir_one(dir)) {
      impl_->set_error(errno_text("mkdir"));
      return false;
    }
    if (impl_->path.size() >= sizeof(sockaddr_un::sun_path)) {
      impl_->set_error("socket path longer than sockaddr_un");
      return false;
    }

    struct stat st {};
    if (::stat(impl_->path.c_str(), &st) == 0) {
      if (!S_ISSOCK(st.st_mode)) {
        impl_->set_error("socket path exists and is not a socket");
        return false;
      }
      ::unlink(impl_->path.c_str());
    }

    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      impl_->set_error(errno_text("socket"));
      return false;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", impl_->path.c_str());
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
      impl_->set_error(errno_text("bind"));
      ::close(fd);
      return false;
    }
    ::chmod(impl_->path.c_str(), 0600);
    if (::listen(fd, 1) != 0) {
      impl_->set_error(errno_text("listen"));
      ::close(fd);
      ::unlink(impl_->path.c_str());
      return false;
    }
    impl_->listen_fd = fd;
    impl_->bound = true;
    impl_->abstract_name.clear();
    if (!options.abstract_name.empty()) {
      sockaddr_un aaddr;
      const socklen_t alen = viple_vr_ipc::make_abstract_addr(options.abstract_name, aaddr);
      const int afd = alen != 0 ? ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0) : -1;
      if (afd >= 0 && ::bind(afd, reinterpret_cast<sockaddr *>(&aaddr), alen) == 0 && ::listen(afd, 4) == 0) {
        impl_->abstract_fd = afd;
        impl_->abstract_name = options.abstract_name;
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] abstract capture socket @" << options.abstract_name << " not available: " << std::strerror(errno)
                           << " (games in the Steam container cannot reach this capture; path socket still listens)";
        if (afd >= 0) {
          ::close(afd);
        }
      }
    }
    impl_->thread = std::thread([this] {
      impl_->thread_main();
    });
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] listening path=" << impl_->path << (impl_->abstract_fd >= 0 ? " abstract=@" + impl_->abstract_name : std::string());
    return true;
  }

  void CaptureServer::stop() {
    if (impl_ == nullptr) {
      return;
    }
    {
      std::lock_guard lock(impl_->mu);
      impl_->stop = true;
      if (impl_->listen_fd >= 0) {
        ::shutdown(impl_->listen_fd, SHUT_RDWR);
      }
      if (impl_->abstract_fd >= 0) {
        ::shutdown(impl_->abstract_fd, SHUT_RDWR);
      }
      for (Impl::Conn &conn : impl_->conns) {
        if (conn.fd >= 0) {
          ::shutdown(conn.fd, SHUT_RDWR);
        }
      }
    }
    if (impl_->thread.joinable()) {
      impl_->thread.join();
    }
    std::lock_guard lock(impl_->mu);
    impl_->drop_queue_locked();
    for (Impl::Conn &conn : impl_->conns) {
      if (conn.fd >= 0) {
        ::close(conn.fd);
        conn.fd = -1;
      }
      close_ring_fds(conn.parked_ring);
      conn = Impl::Conn {};
    }
    if (impl_->listen_fd >= 0) {
      ::close(impl_->listen_fd);
      impl_->listen_fd = -1;
    }
    if (impl_->abstract_fd >= 0) {
      ::close(impl_->abstract_fd);
      impl_->abstract_fd = -1;
    }
    impl_->abstract_name.clear();
    if (impl_->bound && !impl_->path.empty()) {
      ::unlink(impl_->path.c_str());
    }
    impl_->bound = false;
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
    std::lock_guard lock(impl_->mu);
    return impl_->release_locked(conn, epoch, slot);
  }

  bool CaptureServer::release(int conn, uint32_t ring_id, uint32_t epoch, uint32_t slot) {
    std::lock_guard lock(impl_->mu);
    if (conn < 0 || conn >= kMaxConns || ring_id == 0 || impl_->conns[conn].ring_id != ring_id) {
      ++impl_->stats.stale_releases;
      return false;
    }
    return impl_->release_locked(conn, epoch, slot);
  }

  CaptureServer::Stats CaptureServer::stats() const {
    std::lock_guard lock(impl_->mu);
    return impl_->stats;
  }

  const std::string &CaptureServer::socket_path() const {
    return impl_->path;
  }

  const std::string &CaptureServer::abstract_name() const {
    return impl_->abstract_name;
  }

  std::string CaptureServer::last_error() const {
    std::lock_guard lock(impl_->mu);
    return impl_->error;
  }
#endif  // !_WIN32

}  // namespace platf::linux_vr
