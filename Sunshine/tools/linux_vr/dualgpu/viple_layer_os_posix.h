// SPDX-License-Identifier: GPL-3.0-only
// §VR-DUALGPU-WIN（2026-12-08，異色瞳 Windows 化 W4）layer 的作業系統層：Linux／POSIX。
// 這份裡的程式都是從 viple_layer.cpp 與各 .inc 原樣搬過來的（行為不變），只是收成 namespace vos 的函式，
// 讓核心程式不直接碰 /proc、mmap、AF_UNIX、SCM_RIGHTS、futex、訊號、dladdr。Windows 的對應在 viple_layer_os_win32.h，
// 兩份提供同一組名稱（說明見 viple_layer_os_win32.h 檔頭的清單）。
// 髒頁追蹤（viple_layer_dirty.inc）與行程內取樣（viple_layer_prof.inc）整份都是 Linux 專屬，Linux 照舊引入那兩個檔，
// Windows 改引入 viple_layer_win32.inc。
// 這個檔在 viple_layer.cpp 的匿名命名空間之外、vulkan.h 與 viple_vr_ipc.h 之後被引入。
#pragma once

#include <sys/stat.h>

#include <dlfcn.h>
#include <dirent.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// §LINUX-PORTABLE：Ubuntu 22.04 的核心標頭（5.15）沒有這些；執行時由核心決定支不支援（不支援就退回整塊比對），
// 編譯只需要定義。數值與結構照 Linux 6.7 的 linux/userfaultfd.h、linux/fs.h（使用者空間介面，不會變）。
#ifndef UFFD_FEATURE_WP_UNPOPULATED
  #define UFFD_FEATURE_WP_UNPOPULATED (1 << 13)
#endif
#ifndef UFFD_FEATURE_WP_ASYNC
  #define UFFD_FEATURE_WP_ASYNC (1 << 15)
#endif
#ifndef PAGEMAP_SCAN
struct page_region {
  __u64 start, end, categories;
};
struct pm_scan_arg {
  __u64 size, flags, start, end, walk_end, vec, vec_len, max_pages;
  __u64 category_inverted, category_mask, category_anyof_mask, return_mask;
};
  #define PAGEMAP_SCAN _IOWR('f', 16, struct pm_scan_arg)
  #define PAGE_IS_WRITTEN (1 << 1)
  #define PM_SCAN_WP_MATCHING (1 << 0)
  #define PM_SCAN_CHECK_WPASYNC (1 << 1)
#endif

#define VIPLE_LAYER_EXPORT __attribute__((visibility("default")))

namespace vos {

  // ---------------------------------------------------------------- 名稱與常數

  /// 擷取環匯出的記憶體 handle：Linux 是 fd（OPAQUE_FD）
  using Handle = int;
  inline constexpr VkExternalMemoryHandleTypeFlagBits kExtMemType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  /// driver_leaf()／ptr_in_lib() 用來認「這個進入點在哪個模組」的檔名片段
  inline constexpr const char *kExternalMemoryExt = "VK_KHR_external_memory_fd";  // 匯出記憶體的擴充（擷取環）
  inline constexpr int kImportMemoryStype = (int) VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
  inline constexpr const char *kLayerLibFrag = "libVkLayer_viple_dualgpu";
  inline constexpr const char *kLoaderLibFrag = "libvulkan.so";

  // ---------------------------------------------------------------- 時間、執行緒

  inline uint64_t mono_ns() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
  }

  inline long tid_now() { return (long) syscall(SYS_gettid); }

  /// 執行緒名稱（/proc/self/task/<tid>/comm），讀不到就空字串；只在印 THREAD-WAIT 時呼叫
  inline void thread_name(long tid, char *buf, size_t n) {
    if (!buf || !n) return;
    buf[0] = 0;
    if (tid <= 0) return;
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(buf, n, f)) buf[strcspn(buf, "\r\n")] = 0;
    else buf[0] = 0;
    fclose(f);
  }

  /// *addr 還是 val 就睡，最多 timeout_ns（漏掉喚醒最多晚這麼久）
  inline void futex_wait(int *addr, int val, long timeout_ns) {
    timespec ts {0, timeout_ns};
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, &ts, nullptr, 0);
  }

  inline void futex_wake(int *addr) { syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0); }
  inline void futex_wake_all(int *addr) { syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 0x7fffffff, nullptr, nullptr, 0); }

  inline void local_time(time_t t, tm *out) { localtime_r(&t, out); }

  inline int make_dir(const char *path) { return mkdir(path, 0755); }

  /// 偵錯：讓不是祖先的 gdb 也能附加（ptrace_scope=1）
  inline void allow_any_tracer() { prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY); }

  /// layer 不可被 loader 卸載（背景執行緒）：Linux 靠連結參數 -z nodelete，這裡不用做事
  inline void pin_self() {}

  // ---------------------------------------------------------------- 卡住時的診斷（B8e）

  /// 行程內每條執行緒：fn(tid 字串, comm, state, wchan)
  template <class F>
  void each_thread(F &&fn) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *e;
    char path[128];
    while ((e = readdir(d))) {
      if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
      char comm[32] = "?";
      char wch[64] = "";
      char st = '?';
      snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
      if (FILE *f = fopen(path, "r")) {
        if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0;
        fclose(f);
      }
      snprintf(path, sizeof path, "/proc/self/task/%s/stat", e->d_name);
      if (FILE *f = fopen(path, "r")) {
        char buf[512];
        if (fgets(buf, sizeof buf, f)) {
          char *p = strrchr(buf, ')');
          if (p && p[1] == ' ') st = p[2];
        }
        fclose(f);
      }
      snprintf(path, sizeof path, "/proc/self/task/%s/wchan", e->d_name);
      if (FILE *f = fopen(path, "r")) {
        if (!fgets(wch, sizeof wch, f)) wch[0] = 0;
        wch[strcspn(wch, "\n")] = 0;
        fclose(f);
      }
      fn(e->d_name, comm, st, wch);
    }
    closedir(d);
  }

  inline int g_bt_sig = 0;

  // 訊號處理程式跑在被中斷的那條緒上，backtrace() 因此拿到那一條緒的堆疊。
  inline void bt_handler(int, siginfo_t *, void *) {
    static std::atomic<int> busy {0};
    if (busy.exchange(1)) return;
    char hdr[64];
    int n = snprintf(hdr, sizeof hdr, "  [BT tid=%ld]\n", tid_now());
    if (n > 0) (void) write(2, hdr, (size_t) n < sizeof hdr ? (size_t) n : sizeof hdr);
    void *bt[40];
    int nb = backtrace(bt, 40);
    backtrace_symbols_fd(bt, nb, 2);
    busy.store(0);
  }

  /// 裝好背蹤訊號：1＝可以用、0＝裝不起來、-1＝訊號已被別人佔用（bt_sig() 是哪一個）
  inline int bt_arm() {
    g_bt_sig = SIGRTMAX - 4;
    struct sigaction sa {};
    sa.sa_sigaction = bt_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    struct sigaction old {};
    // §REVIEW-1215 R031：先查原本的 handler，確定是 SIG_DFL 才安裝，避免衝突時覆蓋掉別人的訊號處理
    if (sigaction(g_bt_sig, nullptr, &old) != 0) return 0;
    if (old.sa_handler != SIG_DFL || (old.sa_flags & SA_SIGINFO)) return -1;
    if (sigaction(g_bt_sig, &sa, nullptr) != 0) return 0;
    return 1;
  }

  inline int bt_sig() { return g_bt_sig; }

  /// 對自己以外的每條執行緒送背蹤訊號（各自印到 stderr）。列不出執行緒回 false
  inline bool bt_signal_others(long self) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d))) {
      if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
      long tid = atol(e->d_name);
      if (tid == self) continue;
      syscall(SYS_tgkill, getpid(), tid, g_bt_sig);
      struct timespec ts {0, 30000000};
      nanosleep(&ts, nullptr);
    }
    closedir(d);
    return true;
  }

  inline volatile sig_atomic_t *g_segv_phase = nullptr;

  inline void segv_handler(int sig, siginfo_t *info, void *uctx) {
    (void) sig;
    (void) uctx;
    char buf[160];
    int n = snprintf(buf, sizeof buf, "\n[VIPLE-MIRROR] SIGSEGV phase=%d addr=%p\n", g_segv_phase ? (int) *g_segv_phase : 0, info ? info->si_addr : nullptr);
    if (n > 0) {
      if ((size_t) n > sizeof buf) n = (int) sizeof buf;
      (void) write(2, buf, (size_t) n);
      int fd = open("/tmp/viple_layer_segv.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd >= 0) {
        (void) write(fd, buf, (size_t) n);
        void *bt[48];
        int nb = backtrace(bt, 48);
        backtrace_symbols_fd(bt, nb, fd);
        backtrace_symbols_fd(bt, nb, 2);
        close(fd);
      }
    }
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);
  }

  /// 開發用（VIPLE_MIRROR_SEGV=1）：記憶體存取錯誤時印出 *phase（死在哪一步）與背蹤
  inline void install_segv_report(volatile sig_atomic_t *phase) {
    g_segv_phase = phase;
    struct sigaction sa {};
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
  }

  // ---------------------------------------------------------------- 模組

  /// §DUAL-WD：Linux 不抓別的執行緒的堆疊（看門狗改列每條執行緒的 state／wchan，見 b8e_thread_dump）
  inline std::string stack_line(long, uint8_t *, size_t, int) { return std::string(); }

  struct ModInfo {
    const char *file = nullptr;  ///< 模組路徑
    const char *sym = nullptr;  ///< 最近的符號（拿不到是 nullptr）
    void *base = nullptr;  ///< 模組載入位址
  };

  inline bool module_of(const void *addr, ModInfo *mi) {
    Dl_info di {};
    if (dladdr(addr, &di) == 0) return false;
    mi->file = di.dli_fname;
    mi->sym = di.dli_sname;
    mi->base = di.dli_fbase;
    return true;
  }

  // ---------------------------------------------------------------- log 的實際輸出

  inline void write_all(int fd, const char *p, size_t n) {
    while (n) {
      ssize_t w = write(fd, p, n);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        return;
      }
      p += w;
      n -= (size_t) w;
    }
  }

  inline void log_stderr(const char *p, size_t n) { write_all(2, p, n); }

  /// append＝附加，否則覆寫
  inline void file_put(const std::string &path, const std::string &data, bool append) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0644);
    if (fd < 0) return;
    write_all(fd, data.data(), data.size());
    close(fd);
  }

  // ---------------------------------------------------------------- 對齊的配置（第二張卡的命令佇列）

  inline void *aligned_buf_alloc(size_t align, size_t n) { return aligned_alloc(align, n); }

  inline void aligned_buf_free(void *p) { free(p); }

  // ---------------------------------------------------------------- 主機記憶體的 CPU 影子

  /// watch：Windows 用來決定要不要帶寫入監看；Linux 的髒頁追蹤在 wp_reg() 另外註冊，這裡不管
  inline void *shadow_alloc(size_t n, bool watch) {
    (void) watch;
    void *p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
  }

  inline void shadow_free(void *p, size_t n) { munmap(p, n); }

  // 一大塊匿名記憶體分小段解除映射：munmap 要拿整個行程的 mmap 寫鎖，一次放 64 MB 會讓別的執行緒的缺頁與驅動呼叫跟著等好幾毫秒
  inline void shadow_free_slow(void *p, size_t n) {
    if (!p || !n) return;
    const size_t step = 1u << 20;
    for (size_t off = 0; off < n; off += step) {
      munmap((uint8_t *) p + off, std::min(step, n - off));
      usleep(150);
    }
  }

  // ---------------------------------------------------------------- eye_state（OpenXR runtime 寫的眼別狀態）

  /// 映射 $XDG_RUNTIME_DIR/viple-vr/eye_state（唯讀）；*how 是給 log 的來源說明（Linux 是空字串，log 跟搬進這個檔之前一樣）
  inline void *eye_state_map(size_t n, const char **how) {
    *how = "";
    // 目錄規則要跟寫這個檔的 runtime（viple_xr_platform_posix.h 的 runtime_dir()）逐字相同：
    // XDG_RUNTIME_DIR 是絕對路徑就用它，否則用每個 uid 一個的暫存目錄
    std::string path = viple_vr_ipc::runtime_socket_dir(getenv("XDG_RUNTIME_DIR"), getuid()) + "/eye_state";
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;
    // §REVIEW-1215 R031：檔案比映射長度短時 mmap 仍會成功，讀取會 SIGBUS；先確認大小（對齊 Windows 的 GetFileSizeEx 檢查）
    struct stat st {};
    if (fstat(fd, &st) != 0 || (uint64_t) st.st_size < (uint64_t) n) {
      close(fd);
      return nullptr;
    }
    void *p = mmap(nullptr, n, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? nullptr : p;
  }

  inline void eye_state_unmap(void *p, size_t n) { munmap(p, n); }

  // ---------------------------------------------------------------- 連線（擷取 VXR1／VXR2、控制通道）
  // 連線 id 就是 socket fd（< 0＝沒有）。

  /// server 給的 abstract 名稱（核對對方 uid＝自己）
  inline int conn_connect_name(const std::string &name, std::string *err) { return viple_vr_ipc::connect_abstract(name, getuid(), err); }

  /// 路徑式：$XDG_RUNTIME_DIR/viple-vr/<file>，試一次
  inline int conn_connect_dir(const char *file) {
    // §REVIEW-1224 S4-7：目錄跟 server（default_capture_socket_path()）與 runtime 同一個規則；連上之後核對對方是同一個帳號
    // （跟 conn_connect_name() 一樣），不是就不送
    const std::string path = viple_vr_ipc::runtime_socket_dir(getenv("XDG_RUNTIME_DIR"), getuid()) + "/" + file;
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) return -1;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, (sockaddr *) &addr, sizeof addr) == 0 && viple_vr_ipc::peer_uid(fd) == getuid()) return fd;
    if (fd >= 0) close(fd);
    return -1;
  }

  inline ssize_t conn_send(int fd, const void *p, size_t n) { return send(fd, p, n, MSG_NOSIGNAL); }

  inline ssize_t conn_send_nb(int fd, const void *p, size_t n) { return send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT); }

  /// 不阻塞；沒有資料回 -1、errno＝EAGAIN；對方關閉回 0
  inline ssize_t conn_recv_nb(int fd, void *p, size_t n) { return recv(fd, p, n, MSG_DONTWAIT); }

  /// 一則訊息＋nh 個記憶體 handle（SCM_RIGHTS）。handle 送完由呼叫端交給 handle_after_send()
  inline bool conn_send_handles(int fd, const void *msg, size_t size, const Handle *fds, int nh) {
    char ctrl[CMSG_SPACE(sizeof(int) * 8)] {};
    if (nh < 0 || nh > 8) return false;
    iovec iov {(void *) msg, size};
    msghdr mh {};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctrl;
    mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t) nh);
    cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t) nh);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t) nh);
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t) size;
  }

  inline void conn_close(int fd) { close(fd); }

  /// 控制通道：abstract socket viplestream-vr-<uid>
  inline int ctl_connect(std::string *err) {
    const uid_t uid = getuid();
    return viple_vr_ipc::connect_abstract(viple_vr_ipc::control_name(uid), uid, err);
  }

  inline viple_vr_ipc::HandshakeResult ctl_handshake(int fd, const viple_vr_ipc::Hello &hello, int timeout_ms) { return viple_vr_ipc::handshake(fd, hello, timeout_ms); }

  /// Wine／Proton 的輔助程式（和遊戲同一棵行程樹、SteamAppId 也一樣）：layer 一律直通
  inline bool helper_process(std::string *comm) {
    *comm = viple_vr_ipc::self_comm();
    return viple_vr_ipc::is_wine_helper_comm(comm->c_str());
  }

  // ---------------------------------------------------------------- 擷取環的記憶體匯出

  /// 每次匯出一個新的 fd（送給接收端後由 handle_after_send() 關掉，接收端手上有自己的一份）
  inline bool export_mem(PFN_vkGetDeviceProcAddr gdpa, PFN_vkGetMemoryFdKHR get_fd, VkDevice dev, VkDeviceMemory mem, Handle *out) {
    (void) gdpa;
    VkMemoryGetFdInfoKHR gi {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gi.memory = mem;
    gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    return get_fd && get_fd(dev, &gi, out) == VK_SUCCESS;
  }

  inline void handle_after_send(Handle h) { close(h); }

  /// 擷取環的記憶體要釋放了（Windows 要關掉留著的 handle；Linux 的 fd 早就關了）
  inline void export_forget(VkDevice dev, VkDeviceMemory mem) {
    (void) dev;
    (void) mem;
  }

}  // namespace vos
