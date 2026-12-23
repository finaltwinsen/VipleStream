/**
 * @file src/platform/linux/display_wake.cpp
 * @brief §VIPLE-WAKE：擷取找不到螢幕時，先把休眠中的螢幕叫醒再重試。
 *
 * 2026-12-03 CachyOS（KDE Plasma 6 Wayland、kwin 6.8.3）實測：
 * - PowerDevil 閒置關螢幕後，所有接頭 `enabled=disabled`、`dpms=Off`，KMS 找不到有 framebuffer 的
 *   plane，擷取初始化失敗。
 * - `org.freedesktop.ScreenSaver.SimulateUserActivity` 叫不醒（3 秒內 sysfs 沒變）。
 * - 新建一顆 uinput 滑鼠、等 400 ms 讓 compositor 打開它、再左右各移 1 px：約 0.65 秒後兩台 HDMI
 *   都變成 `enabled`／`dpms=On`。
 * - 實體關掉的 DP 螢幕是 `disconnected`，軟體叫不醒；這時只能擷取其他還接著的螢幕。
 */
#include "display_wake.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gio/gio.h>
#include <libevdev/libevdev-uinput.h>
#include <libevdev/libevdev.h>

#include "src/logging.h"

extern char **environ;

using namespace std::literals;

namespace platf::display_wake {
  namespace {
    namespace fs = std::filesystem;
    using clock = std::chrono::steady_clock;

    constexpr auto kBudget = 6s;  ///< 一次喚醒最多等多久
    constexpr auto kSettle = 300ms;  ///< 新的 uinput 裝置要等 compositor 打開才收得到事件
    constexpr auto kNudgeEvery = 400ms;
    constexpr auto kFallbackAfter = 1500ms;  ///< uinput 這麼久還沒效才補 D-Bus／kscreen-doctor
    constexpr auto kPoll = 100ms;
    constexpr auto kReadyEvery = 300ms;  ///< ready() 通常是整套 KMS 列舉（會寫 log），不要每 100 ms 叫一次
    constexpr auto kCooldown = 15s;
    constexpr auto kLitGrace = 2s;  ///< 接頭已點亮、ready() 仍不成立這麼久就不再等（問題不在休眠）。實測點亮到可擷取約 0.4～0.65 秒，留餘裕

    std::mutex g_mtx;
    clock::time_point g_cooldown_until {};

    std::string read_trim(const fs::path &p) {
      std::ifstream in(p);
      std::string s;
      std::getline(in, s);
      while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
      }
      return s;
    }

    /// 有沒有任何 DRM 接頭被 compositor 點亮（有 CRTC 在跑）。讀不到 sysfs 時當成「不知道」→ true。
    bool any_connector_enabled() {
      std::error_code ec;
      fs::directory_iterator it {"/sys/class/drm", ec};
      if (ec) {
        return true;
      }
      bool saw_any = false;
      for (const auto &entry : it) {
        const auto name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') == std::string::npos) {
          continue;
        }
        const auto enabled = read_trim(entry.path() / "enabled");
        if (enabled.empty()) {
          continue;
        }
        saw_any = true;
        if (enabled == "enabled") {
          return true;
        }
      }
      return !saw_any;
    }

    /// 暫時的 uinput 滑鼠。解構時拆掉，不留一顆常駐裝置（KDE 有「插滑鼠就停用觸控板」之類的設定會被它觸發）。
    class nudge_mouse_t {
    public:
      nudge_mouse_t() {
        dev_ = libevdev_new();
        if (!dev_) {
          err_ = "libevdev_new failed";
          return;
        }
        libevdev_set_name(dev_, "VipleStream display wake");
        libevdev_set_id_bustype(dev_, BUS_VIRTUAL);
        libevdev_enable_event_type(dev_, EV_REL);
        libevdev_enable_event_code(dev_, EV_REL, REL_X, nullptr);
        libevdev_enable_event_code(dev_, EV_REL, REL_Y, nullptr);
        // libinput 要有按鍵才會把它當成指標裝置；這顆鍵永遠不會被按。
        libevdev_enable_event_type(dev_, EV_KEY);
        libevdev_enable_event_code(dev_, EV_KEY, BTN_LEFT, nullptr);
        const int rc = libevdev_uinput_create_from_device(dev_, LIBEVDEV_UINPUT_OPEN_MANAGED, &uinput_);
        if (rc < 0) {
          uinput_ = nullptr;
          err_ = std::string {"uinput create failed: "} + std::strerror(-rc);
        }
      }

      ~nudge_mouse_t() {
        if (uinput_) {
          libevdev_uinput_destroy(uinput_);
        }
        if (dev_) {
          libevdev_free(dev_);
        }
      }

      nudge_mouse_t(const nudge_mouse_t &) = delete;
      nudge_mouse_t &operator=(const nudge_mouse_t &) = delete;

      bool ok() const {
        return uinput_ != nullptr;
      }

      const std::string &error() const {
        return err_;
      }

      /// 右 1 px、左 1 px，游標淨位移為 0。
      void nudge() {
        if (!uinput_) {
          return;
        }
        libevdev_uinput_write_event(uinput_, EV_REL, REL_X, 1);
        libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
        std::this_thread::sleep_for(15ms);
        libevdev_uinput_write_event(uinput_, EV_REL, REL_X, -1);
        libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
      }

    private:
      libevdev *dev_ = nullptr;
      libevdev_uinput *uinput_ = nullptr;
      std::string err_;
    };

    bool desktop_is(std::string_view needle) {
      const char *v = std::getenv("XDG_CURRENT_DESKTOP");
      if (!v) {
        return false;
      }
      std::string s {v};
      std::string n {needle};
      std::transform(s.begin(), s.end(), s.begin(), ::toupper);
      std::transform(n.begin(), n.end(), n.begin(), ::toupper);
      return s.find(n) != std::string::npos;
    }

    /// 到 deadline 還剩幾毫秒（下限 0）
    int remaining_ms(clock::time_point deadline) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
      return left > 0 ? static_cast<int>(left) : 0;
    }

    struct BusWait {
      GMainLoop *loop = nullptr;
      GDBusConnection *bus = nullptr;
      GError *err = nullptr;
      GCancellable *cancel = nullptr;
      bool done = false;
      bool timed_out = false;
    };

    void bus_ready_cb(GObject *, GAsyncResult *res, gpointer userdata) {
      auto *w = static_cast<BusWait *>(userdata);
      w->bus = g_bus_get_finish(res, &w->err);
      w->done = true;
      g_main_loop_quit(w->loop);
    }

    gboolean bus_timeout_cb(gpointer userdata) {
      auto *w = static_cast<BusWait *>(userdata);
      w->timed_out = true;
      if (w->cancel) {
        g_cancellable_cancel(w->cancel);
      }
      if (w->loop) {
        g_main_loop_quit(w->loop);
      }
      return G_SOURCE_REMOVE;
    }

    /// D-Bus 盡力而為：每一個呼叫失敗都只記 debug。回傳有幾個呼叫成功送達。
    /// §REVIEW-1203：每個呼叫的逾時從喚醒的剩餘預算扣（最多 1 秒），預算用完就不再送。
    int dbus_wake(clock::time_point deadline) {
      const int wait_ms = remaining_ms(deadline);
      if (wait_ms < 100) {
        return 0;
      }
      // §REVIEW-1215 R006：原本 g_bus_get_sync 沒逾時（GLib 預設約 25 秒），又整段持著 g_mtx；
      // 改用可取消的異步連線搭本機 GMainContext，等待上限取喚醒剩餘預算。
      GMainContext *ctx = g_main_context_new();
      g_main_context_push_thread_default(ctx);
      auto *wait = new BusWait {};
      wait->loop = g_main_loop_new(ctx, FALSE);
      wait->cancel = g_cancellable_new();
      g_bus_get(G_BUS_TYPE_SESSION, wait->cancel, bus_ready_cb, wait);
      // 逾時要掛在這個私有 context 上：g_timeout_add 一律掛全域預設 context，沒有人跑它就不會觸發，
      // 有托盤時則會在主執行緒觸發、和這條執行緒搶同一份狀態。
      GSource *timeout_src = g_timeout_source_new(static_cast<guint>(wait_ms));
      g_source_set_callback(timeout_src, bus_timeout_cb, wait, nullptr);
      g_source_attach(timeout_src, ctx);
      g_main_loop_run(wait->loop);
      g_source_destroy(timeout_src);  // 已經觸發過（回 G_SOURCE_REMOVE）再 destroy 也沒有問題
      g_source_unref(timeout_src);
      if (!wait->done) {
        // 取消後再讓回呼跑一小段時間才能安全釋放狀態；真的沒回來就留給行程回收，不 free 還在用的 callback 狀態
        const auto drain_deadline = clock::now() + 100ms;
        while (!wait->done && clock::now() < drain_deadline) {
          while (g_main_context_iteration(ctx, FALSE)) {
          }
          if (!wait->done) {
            std::this_thread::sleep_for(1ms);
          }
        }
      }
      if (!wait->done) {
        g_main_context_pop_thread_default(ctx);
        BOOST_LOG(debug) << "[VIPLE-WAKE] session bus request did not finish after cancel; abandoning it"sv;
        return 0;
      }
      GDBusConnection *bus = wait->bus;
      GError *err = wait->err;
      const bool timed_out = wait->timed_out;
      g_clear_object(&wait->cancel);
      g_main_loop_unref(wait->loop);
      g_main_context_pop_thread_default(ctx);
      g_main_context_unref(ctx);
      delete wait;
      if (!bus) {
        BOOST_LOG(info) << "[VIPLE-WAKE] session bus unavailable"sv << (timed_out ? " (timed out)"sv : ""sv) << ": "sv
                        << (err ? err->message : "?");
        if (err) {
          g_error_free(err);
        }
        return 0;
      }
      int sent = 0;
      auto call = [&](const char *dest, const char *path, const char *iface, const char *method, GVariant *params) {
        const int timeout_ms = std::min(1000, remaining_ms(deadline));
        if (timeout_ms < 100) {
          if (params) {
            // 浮動參照的 GVariant 沒送出去要自己釋放
            g_variant_unref(g_variant_ref_sink(params));
          }
          return;
        }
        GError *e = nullptr;
        GVariant *r = g_dbus_connection_call_sync(bus, dest, path, iface, method, params, nullptr, G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &e);
        if (r) {
          g_variant_unref(r);
          ++sent;
          BOOST_LOG(info) << "[VIPLE-WAKE] dbus "sv << iface << '.' << method << " ok"sv;
        } else {
          BOOST_LOG(debug) << "[VIPLE-WAKE] dbus "sv << iface << '.' << method << " failed: "sv << (e ? e->message : "?");
          if (e) {
            g_error_free(e);
          }
        }
      };
      // KDE 6.8 實測叫不醒，但其他實作（xfce4-screensaver 等）會把它當成使用者活動。
      call("org.freedesktop.ScreenSaver", "/ScreenSaver", "org.freedesktop.ScreenSaver", "SimulateUserActivity", nullptr);
      if (desktop_is("GNOME")) {
        // 0 = on。GNOME 這條沒有在這台實測（CachyOS 是 KDE）。
        call("org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig", "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", "org.gnome.Mutter.DisplayConfig", "PowerSaveMode", g_variant_new_int32(0)));
      }
      g_object_unref(bus);
      return sent;
    }

    /// KDE：kscreen-doctor --dpms on（走 kde_output_dpms 協定）。找不到程式或逾時就算了。
    /// §REVIEW-1203：等待上限是 3 秒與喚醒剩餘預算取小。
    bool kscreen_dpms_on(clock::time_point budget_deadline) {
      if (!desktop_is("KDE") || remaining_ms(budget_deadline) < 100) {
        return false;
      }
      posix_spawn_file_actions_t fa;
      posix_spawn_file_actions_init(&fa);
      posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
      posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
      posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
      // §REVIEW-1223 R9-L5：server 的監聽 socket 沒有 O_CLOEXEC，不留給子行程（逾時時它可能活得比 server 久）
      posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
      char a0[] = "kscreen-doctor";
      char a1[] = "--dpms";
      char a2[] = "on";
      char *argv[] = {a0, a1, a2, nullptr};
      pid_t pid = -1;
      const int rc = posix_spawnp(&pid, "kscreen-doctor", &fa, nullptr, argv, environ);
      posix_spawn_file_actions_destroy(&fa);
      if (rc != 0) {
        BOOST_LOG(info) << "[VIPLE-WAKE] kscreen-doctor not started: "sv << std::strerror(rc);
        return false;
      }
      const auto deadline = std::min(clock::now() + 3s, budget_deadline);
      while (clock::now() < deadline) {
        int status = 0;
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
          const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
          BOOST_LOG(info) << "[VIPLE-WAKE] kscreen-doctor --dpms on exit="sv << (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
          return ok;
        }
        if (w < 0) {
          // SIGCHLD 被設成忽略時子行程會自己被收走（ECHILD）。
          return true;
        }
        std::this_thread::sleep_for(50ms);
      }
      // 只殺自己剛 spawn 的這一個 pid。
      kill(pid, SIGKILL);
      waitpid(pid, nullptr, 0);
      BOOST_LOG(info) << "[VIPLE-WAKE] kscreen-doctor timed out"sv;
      return false;
    }
  }  // namespace

  std::string connector_summary() {
    std::error_code ec;
    std::vector<std::string> parts;
    for (const auto &entry : fs::directory_iterator {"/sys/class/drm", ec}) {
      const auto name = entry.path().filename().string();
      if (name.rfind("card", 0) != 0 || name.find('-') == std::string::npos) {
        continue;
      }
      const auto status = read_trim(entry.path() / "status");
      if (status.empty() || status == "disconnected") {
        // 沒接（或實體關機的 DP 螢幕）只計數，不逐一列出
        if (!status.empty()) {
          parts.emplace_back(name + "=disconnected");
        }
        continue;
      }
      parts.emplace_back(name + '=' + status + '/' + read_trim(entry.path() / "enabled") + "/dpms=" + read_trim(entry.path() / "dpms"));
    }
    std::sort(parts.begin(), parts.end());
    std::ostringstream ss;
    for (size_t i = 0; i < parts.size(); ++i) {
      ss << (i ? " " : "") << parts[i];
    }
    return parts.empty() ? std::string {"(no drm connectors)"} : ss.str();
  }

  bool wake_and_wait(std::string_view why, const std::function<bool()> &ready) {
    std::lock_guard lk {g_mtx};

    if (ready()) {
      return true;
    }

    const auto start = clock::now();
    if (start < g_cooldown_until) {
      BOOST_LOG(debug) << "[VIPLE-WAKE] skip ("sv << why << "): cooling down after a failed wake"sv;
      return false;
    }

    if (any_connector_enabled()) {
      // 已經有點亮的接頭，問題不在休眠（權限、索引、編碼器…），叫醒沒有用。
      g_cooldown_until = start + kCooldown;
      BOOST_LOG(info) << "[VIPLE-WAKE] displays are lit but capture is not ready ("sv << why << "); not waking: "sv << connector_summary();
      return false;
    }

    BOOST_LOG(info) << "[VIPLE-WAKE] no usable display ("sv << why << "), waking: "sv << connector_summary();

    std::string method = "uinput";
    nudge_mouse_t mouse;
    if (!mouse.ok()) {
      BOOST_LOG(warning) << "[VIPLE-WAKE] "sv << mouse.error() << " -- falling back to D-Bus only"sv;
      method = "dbus";
    } else {
      std::this_thread::sleep_for(kSettle);
    }

    bool fallback_done = false;
    auto last_nudge = clock::time_point {};
    auto last_ready = clock::time_point {};
    // §REVIEW-1203 #25：接頭已經點亮、ready() 卻一直不成立（例如螢幕接在內顯、這次要的是 NVIDIA 的 CUDA 擷取）：
    // 問題不在休眠，再等也沒用，不要等滿預算、也不要寫 dummy plug 的警告與冷卻。
    auto lit_since = clock::time_point {};
    bool lit_not_ready = false;
    bool ok = false;
    int checks = 0;
    const auto deadline = start + kBudget;
    while (clock::now() < deadline) {
      const auto now = clock::now();
      if (mouse.ok() && now - last_nudge >= kNudgeEvery) {
        mouse.nudge();
        last_nudge = now;
      }
      if (!fallback_done && (!mouse.ok() || now - start >= kFallbackAfter)) {
        fallback_done = true;
        const int sent = dbus_wake(deadline);
        const bool ks = kscreen_dpms_on(deadline);
        if (sent && mouse.ok()) {
          method += "+dbus";
        }
        if (ks) {
          method += "+kscreen";
        }
      }
      if (any_connector_enabled() && now - last_ready >= kReadyEvery) {
        if (lit_since == clock::time_point {}) {
          lit_since = now;
        }
        last_ready = now;
        ++checks;
        if (ready()) {
          ok = true;
          break;
        }
        if (clock::now() - lit_since >= kLitGrace) {
          lit_not_ready = true;
          break;
        }
      }
      std::this_thread::sleep_for(kPoll);
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count();
    if (ok) {
      g_cooldown_until = {};
      BOOST_LOG(info) << "[VIPLE-WAKE] display ready after "sv << ms << " ms via "sv << method << " ("sv << why << "): "sv << connector_summary();
      return true;
    }

    if (lit_not_ready) {
      BOOST_LOG(info) << "[VIPLE-WAKE] displays are lit after "sv << ms << " ms via "sv << method << " ("sv << why
                      << "), but none is usable for this capture: "sv << connector_summary();
      return false;
    }

    g_cooldown_until = clock::now() + kCooldown;
    BOOST_LOG(warning) << "[VIPLE-WAKE] still no usable display after "sv << ms << " ms (" << why << ", method="sv << method
                       << ", ready checks="sv << checks << "): "sv << connector_summary();
    BOOST_LOG(warning) << "[VIPLE-WAKE] a monitor that is powered off (DP shows 'disconnected') cannot be woken by software. "
                          "Keep one display powered (power saving is fine), or attach an HDMI/DP dummy plug."sv;
    return false;
  }

}  // namespace platf::display_wake
