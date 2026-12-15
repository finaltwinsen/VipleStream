// §VR-XR-PORT（2026-12-08）OpenXR runtime 平台層的 Linux 實作。介面說明在 viple_xr_platform.h。
// 這裡的程式是從 viple_openxr.cpp（mono_ns、sleep_until_ns、停頓診斷的 wd_*、共享檔、statfs 檢查）與
// viple_xr_log.h（log_write_all）原樣搬過來的，行為不變；只把散在各處的「$XDG_RUNTIME_DIR/viple-vr」收成 runtime_dir()。
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#include <link.h>

#define VIPLE_XR_EXPORT __attribute__((visibility("default")))

namespace viple_xr::plat {

  // ---------------------------------------------------------------- 時間

  inline int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000ll + ts.tv_nsec;
  }

  inline void sleep_until_ns(int64_t t) {
    timespec ts {(time_t) (t / 1000000000ll), (long) (t % 1000000000ll)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
  }

  inline void sleep_ms(int ms) {
    usleep((useconds_t) ms * 1000);
  }

  inline void wall_clock(int *h, int *m, int *s, long *ms) {
    timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    tm tmv;
    localtime_r(&wall.tv_sec, &tmv);
    *h = tmv.tm_hour;
    *m = tmv.tm_min;
    *s = tmv.tm_sec;
    *ms = wall.tv_nsec / 1000000;
  }

  // ---------------------------------------------------------------- 行程

  inline uint32_t process_id() {
    return (uint32_t) getpid();
  }

  inline int current_tid() {
    return (int) syscall(SYS_gettid);
  }

  /// 主執行緒的 tid（Linux＝pid）；停頓診斷用
  inline int main_tid() {
    return (int) getpid();
  }

  /// 讓 runtime 不會被 loader 卸載（背景執行緒到行程結束都在）。Linux 由連結參數 -z nodelete 做到，這裡什麼都不做。
  inline void pin_module(const void *) {}

  // ---------------------------------------------------------------- 路徑式退路的目錄與共享檔

  inline std::string runtime_dir() {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    // §REVIEW-1215 R033：沒有 XDG_RUNTIME_DIR 時不能退回大家共用的 /tmp/viple-vr（別的帳號可先佔住、放符號連結）；
    // 比照 §REVIEW-1213 M9 的規則，改成每個 uid 一個目錄，並在目錄檢查與 map_shared_file 核對擁有者及權限。
    if (xdg && xdg[0] == '/') return std::string(xdg) + "/viple-vr";
    return "/tmp/viple-vr-" + std::to_string((unsigned long) getuid());
  }

  inline std::string runtime_path(const char *name) {
    return runtime_dir() + "/" + name;
  }

  inline void ensure_dir(const std::string &dir) {
    // §REVIEW-1215 R033：只接受自己擁有、沒有 group/other 權限的目錄；既有的 symlink 或他人目錄不接受。
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return;
    struct stat st {};
    if (lstat(dir.c_str(), &st) != 0) return;
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
      return;
    }
  }

  // create=true：可讀寫，不在就建、大小設成 bytes；create=false：唯讀，檔案不在或比 bytes 小就回 nullptr。
  inline void *map_shared_file(const std::string &path, size_t bytes, bool create) {
    // §REVIEW-1215 R033：用 openat＋O_NOFOLLOW 開自己的目錄裡的檔，並在 ftruncate／mmap 前核對目錄與檔案的擁有者、類型、權限與 link 數，
    // 避免其他使用者預放符號連結或用共用目錄把受害者的檔案截斷。
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash + 1 >= path.size()) return nullptr;
    const std::string dir = slash == 0 ? std::string("/") : path.substr(0, slash);
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return nullptr;
    struct stat dst {};
    if (fstat(dfd, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != getuid() || (dst.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
      ::close(dfd);
      return nullptr;
    }
    const int fd = ::openat(dfd, path.c_str() + slash + 1, (create ? (O_RDWR | O_CREAT) : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC, 0600);
    ::close(dfd);
    if (fd < 0) return nullptr;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1) {
      ::close(fd);
      return nullptr;
    }
    if (create && ftruncate(fd, (off_t) bytes) != 0) {
      ::close(fd);
      return nullptr;
    }
    if (fstat(fd, &st) != 0 || (size_t) st.st_size < bytes) {
      ::close(fd);
      return nullptr;
    }
    void *p = ::mmap(nullptr, bytes, create ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) return nullptr;
    return p;
  }

  // viple-vr 目錄裡的 tracking／stamp／eye_state 是每幀都在寫的共享記憶體檔。目錄不在記憶體檔案系統上時
  // （例如測試時把 XDG_RUNTIME_DIR 指到硬碟），寫這些頁有機會被磁碟回寫擋住，遊戲就跟著停。
  inline std::string fs_writeback_warning(const std::string &dir) {
    struct statfs sf {};
    if (statfs(dir.c_str(), &sf) == 0 && sf.f_type != 0x01021994 /* tmpfs */ && sf.f_type != 0x858458f6 /* ramfs */) {
      char buf[600];
      snprintf(buf, sizeof(buf), "WARNING: %s is on a disk-backed filesystem (type 0x%lx); per-frame shared pages can stall on writeback. Point XDG_RUNTIME_DIR at tmpfs.", dir.c_str(), (unsigned long) sf.f_type);
      return buf;
    }
    return std::string();
  }

  // ---------------------------------------------------------------- log 的輸出

  inline void log_write_all(const char *p, size_t n) {
    while (n) {
      const ssize_t w = write(2, p, n);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        return;
      }
      p += w;
      n -= (size_t) w;
    }
  }

  // ---------------------------------------------------------------- 停頓診斷（stall_log = 1）
  // 只讀自己行程的 /proc，不送訊號、不碰遊戲的執行緒。

  inline std::string wd_read(const char *path) {
    char buf[512];
    std::string out;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return out;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) out.assign(buf, (size_t) n);
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
  }

  // 程式位置 → "檔名+位移"（從 /proc/self/maps 找）
  inline std::string wd_where(unsigned long long pc) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return "?";
    char line[512];
    std::string out = "?";
    while (fgets(line, sizeof(line), f)) {
      unsigned long long a = 0, b = 0, off = 0;
      char perm[8] = {}, path[384] = {};
      if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %383[^\n]", &a, &b, perm, &off, path) < 4) continue;
      if (pc < a || pc >= b) continue;
      const char *base = strrchr(path, '/');
      char tmp[448];
      snprintf(tmp, sizeof(tmp), "%s+0x%llx", path[0] ? (base ? base + 1 : path) : "[anon]", pc - a + off);
      out = tmp;
      break;
    }
    fclose(f);
    return out;
  }

  inline std::string wd_thread(int tid) {
    char path[96];
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    const std::string comm = wd_read(path);
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    const std::string st = wd_read(path);
    char state = '?';
    unsigned long long ut = 0, stt = 0;
    const auto rp = st.rfind(')');
    if (rp != std::string::npos) sscanf(st.c_str() + rp + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &state, &ut, &stt);
    snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", tid);
    const std::string sc = wd_read(path);
    std::string detail;
    long long nr = -2;
    unsigned long long a[6] {}, sp = 0, pc = 0;
    if (sc.compare(0, 7, "running") == 0) {
      detail = "running";
    } else if (sscanf(sc.c_str(), "%lld %llx %llx %llx %llx %llx %llx %llx %llx", &nr, &a[0], &a[1], &a[2], &a[3], &a[4], &a[5], &sp, &pc) >= 3) {
      char tmp[640];
      if (nr == -1) {
        sscanf(sc.c_str(), "%lld %llx %llx", &nr, &sp, &pc);
        snprintf(tmp, sizeof(tmp), "not-in-syscall pc=%s", wd_where(pc).c_str());
      } else {
        std::string fdinfo;
        // 第一個參數是檔案描述元的系統呼叫：read write recvfrom sendto recvmsg sendmsg ioctl pread64 fsync fdatasync
        // §REVIEW-1215 R033：改用 <sys/syscall.h> 的 SYS_* 常數，避免在其他架構（例如 aarch64）把別的系統呼叫認成有 fd 參數。
        bool has_fd =
#ifdef SYS_read
          nr == SYS_read ||
#endif
#ifdef SYS_write
          nr == SYS_write ||
#endif
#ifdef SYS_recvfrom
          nr == SYS_recvfrom ||
#endif
#ifdef SYS_sendto
          nr == SYS_sendto ||
#endif
#ifdef SYS_recvmsg
          nr == SYS_recvmsg ||
#endif
#ifdef SYS_sendmsg
          nr == SYS_sendmsg ||
#endif
#ifdef SYS_ioctl
          nr == SYS_ioctl ||
#endif
#ifdef SYS_pread64
          nr == SYS_pread64 ||
#endif
#ifdef SYS_fsync
          nr == SYS_fsync ||
#endif
#ifdef SYS_fdatasync
          nr == SYS_fdatasync ||
#endif
          false;
        if (has_fd) {
          char lp[64], tgt[256] = {};
          snprintf(lp, sizeof(lp), "/proc/self/fd/%llu", a[0]);
          const ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
          if (n > 0) fdinfo = std::string(" fd=") + std::to_string(a[0]) + "->" + std::string(tgt, (size_t) n);
        }
        snprintf(tmp, sizeof(tmp), "syscall=%lld(0x%llx,0x%llx,0x%llx)%s pc=%s", nr, a[0], a[1], a[2], fdinfo.c_str(), wd_where(pc).c_str());
      }
      detail = tmp;
    } else {
      detail = sc;
    }
    char out[900];
    snprintf(out, sizeof(out), "tid=%d(%s) state=%c cpu=%llu+%llu %s", tid, comm.c_str(), state, ut, stt, detail.c_str());
    return out;
  }

  // 行程裡正在跑（R）的執行緒名稱
  inline std::string wd_running() {
    std::string out;
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return out;
    char buf[8192];
    for (;;) {
      const long n = syscall(SYS_getdents64, fd, buf, sizeof(buf));
      if (n <= 0) break;
      for (long off = 0; off < n;) {
        struct D {
          uint64_t ino;
          int64_t offp;
          unsigned short reclen;
          unsigned char type;
          char name[1];
        };
        const D *d = (const D *) (buf + off);
        off += d->reclen;
        if (d->name[0] < '0' || d->name[0] > '9') continue;
        char path[96];
        snprintf(path, sizeof(path), "/proc/self/task/%s/stat", d->name);
        const std::string st = wd_read(path);
        const auto lp = st.find('('), rp = st.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp + 2 >= st.size()) continue;
        if (st[rp + 2] != 'R') continue;
        if (out.size() < 300) out += st.substr(lp + 1, rp - lp - 1) + ",";
      }
    }
    close(fd);
    return out;
  }

}  // namespace viple_xr::plat
