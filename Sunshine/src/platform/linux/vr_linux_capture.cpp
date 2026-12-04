/**
 * @file src/platform/linux/vr_linux_capture.cpp
 * @brief capture.sock 的 server：收 InitMsg／FrameMsg、管三個 slot、回 AckMsg。
 */
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include "src/platform/linux/vr_linux_capture.h"

#include "src/platform/linux/vr_linux_log.h"

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// platform includes
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace platf::linux_vr {
  namespace {
    std::string errno_text(const char *what) {
      return std::string(what) + ": " + std::strerror(errno);
    }

    bool mkdir_one(const std::string &path) {
      if (path.empty() || path == "/") {
        return true;
      }
      if (::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST) {
        return true;
      }
      return false;
    }
  }  // namespace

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
    std::string base = (xdg != nullptr && xdg[0] != '\0') ? xdg : "/tmp";
    return base + "/" + kSocketDir + "/" + kSocketName;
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
    for (int &fd : event.fds) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }

  struct CaptureServer::Impl {
    std::string path;
    /// 這個 server 真的把 socket 綁在 path 上了（listen 成功）。stop() 只在這時才刪 path：路徑可以由設定指定
    /// （vr_linux_capture_socket），指到一個既有的普通檔時 start() 會拒絕，結束時不能把別人的檔刪掉。
    bool bound = false;
    std::string error;
    int listen_fd = -1;
    int client_fd = -1;
    bool stop = false;
    SlotBook book;
    Stats stats;
    std::deque<Event> queue;
    mutable std::mutex mu;
    std::condition_variable cv;
    std::thread thread;
    bool logged_reject = false;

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

    void handle_init(const uint8_t *bytes, size_t size, std::vector<int> fds) {
      ParsedInit parsed = parse_init_message(bytes, size);
      if (!parsed.ok || static_cast<int>(fds.size()) != kSlots) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] rejected init: " << (parsed.ok ? "fd count" : parsed.error)
                           << " fds=" << fds.size();
        close_all(fds);
        return;
      }
      Event event;
      event.kind = Kind::Ring;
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
                      << " version=" << event.ring.version
                      << " pid=" << event.ring.msg.pid
                      << (size > sizeof(InitMsg) ? " extra_bytes=" : "")
                      << (size > sizeof(InitMsg) ? std::to_string(size - sizeof(InitMsg)) : std::string());
      std::lock_guard lock(mu);
      book.reset(event.ring.msg.epoch);
      drop_queue_locked();
      ++stats.inits;
      logged_reject = false;
      push_locked(std::move(event));
    }

    void handle_frame(const uint8_t *bytes, size_t size) {
      ParsedFrame parsed = parse_frame_message(bytes, size);
      if (!parsed.ok) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] rejected frame: " << parsed.error;
        return;
      }
      std::lock_guard lock(mu);
      if (!book.on_frame(parsed.msg.epoch, parsed.msg.slot)) {
        ++stats.rejected_frames;
        if (!logged_reject) {
          logged_reject = true;
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] frame rejected epoch=" << parsed.msg.epoch
                          << " slot=" << parsed.msg.slot
                          << " (held, wrong epoch, or slot out of range); ack not sent";
        }
        return;
      }
      ++stats.frames;
      Event event;
      event.kind = Kind::Frame;
      event.frame = parsed.msg;
      push_locked(std::move(event));
    }

    void serve_client(int fd) {
      while (true) {
        {
          std::lock_guard lock(mu);
          if (stop || client_fd != fd) {
            return;
          }
        }
        pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int polled = ::poll(&pfd, 1, 200);
        if (polled < 0) {
          if (errno == EINTR) {
            continue;
          }
          return;
        }
        if (polled == 0) {
          continue;
        }
        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
          return;
        }
        if ((pfd.revents & (POLLIN | POLLHUP)) == 0) {
          continue;
        }
        std::vector<uint8_t> payload;
        std::vector<int> fds;
        if (!recv_message(fd, payload, fds)) {
          close_all(fds);
          return;
        }
        if (payload.empty()) {
          close_all(fds);
          continue;  // EINTR
        }
        const uint8_t *bytes = payload.data();
        const size_t size = payload.size();
        uint32_t magic = 0;
        if (size >= sizeof(uint32_t)) {
          std::memcpy(&magic, bytes, sizeof(magic));
        }
        if (size >= sizeof(InitMsg) && magic == kProtoMagic) {
          handle_init(bytes, size, std::move(fds));
          continue;
        }
        close_all(fds);
        if (size == sizeof(FrameMsg)) {
          handle_frame(bytes, size);
          continue;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] unrecognized message size=" << size;
        return;
      }
    }

    void thread_main() {
      while (true) {
        {
          std::lock_guard lock(mu);
          if (stop) {
            return;
          }
        }
        pollfd pfd {};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        const int polled = ::poll(&pfd, 1, 200);
        if (polled < 0) {
          if (errno == EINTR) {
            continue;
          }
          return;
        }
        if (polled == 0) {
          continue;
        }
        const int client = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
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
        {
          std::lock_guard lock(mu);
          if (stop) {
            ::close(client);
            return;
          }
          client_fd = client;
          ++stats.connects;
        }
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] client connected";
        serve_client(client);
        {
          std::lock_guard lock(mu);
          if (client_fd == client) {
            ::close(client_fd);
            client_fd = -1;
          }
          // 已排隊的 Frame／Ring 留給上層看完。book 先清掉，晚到的 release 不會再對這條已關的 socket 送 ack。
          book.reset(0);
          ++stats.disconnects;
          Event event;
          event.kind = Kind::Disconnected;
          push_locked(std::move(event));
        }
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] client disconnected";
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
    impl_->book.reset(0);
    impl_->stats = {};
    impl_->logged_reject = false;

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
    impl_->thread = std::thread([this] {
      impl_->thread_main();
    });
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] listening path=" << impl_->path;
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
      if (impl_->client_fd >= 0) {
        ::shutdown(impl_->client_fd, SHUT_RDWR);
      }
    }
    if (impl_->thread.joinable()) {
      impl_->thread.join();
    }
    std::lock_guard lock(impl_->mu);
    impl_->drop_queue_locked();
    if (impl_->client_fd >= 0) {
      ::close(impl_->client_fd);
      impl_->client_fd = -1;
    }
    if (impl_->listen_fd >= 0) {
      ::close(impl_->listen_fd);
      impl_->listen_fd = -1;
    }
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
    std::lock_guard lock(impl_->mu);
    if (!impl_->book.held(slot) || impl_->book.epoch() != epoch) {
      ++impl_->stats.duplicate_releases;
      return false;
    }
    if (impl_->client_fd < 0) {
      return false;
    }
    AckMsg ack {};
    ack.epoch = epoch;
    ack.slot = slot;
    const ssize_t n = ::send(impl_->client_fd, &ack, sizeof(ack), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n != static_cast<ssize_t>(sizeof(ack))) {
      return false;
    }
    impl_->book.release(epoch, slot);
    ++impl_->stats.acks;
    return true;
  }

  CaptureServer::Stats CaptureServer::stats() const {
    std::lock_guard lock(impl_->mu);
    return impl_->stats;
  }

  const std::string &CaptureServer::socket_path() const {
    return impl_->path;
  }

  std::string CaptureServer::last_error() const {
    std::lock_guard lock(impl_->mu);
    return impl_->error;
  }

}  // namespace platf::linux_vr
