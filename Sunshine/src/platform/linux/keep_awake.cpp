/**
 * @file src/platform/linux/keep_awake.cpp
 * @brief §MEDIA-AWAKE／§STREAM-AWAKE：Linux 看影片、操作選單或串流期間擋住「閒置自動睡眠」。
 *
 * 只擋閒置自動睡眠，不擋使用者自己按睡眠，也不擋螢幕關閉。
 * 依序嘗試：
 *   1. session bus 的 org.freedesktop.PowerManagement.Inhibit（KDE、XFCE）
 *   2. session bus 的 org.gnome.SessionManager（GNOME，flags=4 只擋閒置暫停）
 *   3. system bus 的 org.freedesktop.login1.Manager.Inhibit("idle", ..., "block")（無桌面環境時）
 *
 * 前兩個介面會跟著 D-Bus 連線消失，因此自己持有獨立連線並關閉 exit-on-close；
 * 所有 D-Bus 連線與呼叫都放在專屬工作執行緒、逾時 2 秒，不讓 HTTP 或控制執行緒卡住。
 */
#include "keep_awake.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "src/keep_awake_policy.h"
#include "src/logging.h"
#include "src/platform/common.h"

using namespace std::literals;

namespace platf::linux_keep_awake {
  namespace {
    constexpr int k_dbus_timeout_ms = 2000;
    constexpr const char *k_app_name = "VipleStream";
    constexpr const char *k_reason = "VipleStream client activity";

    enum class method_e {
      none,
      freedesktop,
      gnome,
      logind,
    };

    const char *method_name(method_e m) {
      switch (m) {
        case method_e::freedesktop:
          return "org.freedesktop.PowerManagement";
        case method_e::gnome:
          return "org.gnome.SessionManager";
        case method_e::logind:
          return "logind";
        default:
          return "none";
      }
    }

    struct hold_t {
      method_e method = method_e::none;
      GDBusConnection *conn = nullptr;  ///< freedesktop／gnome 專用，持有到釋放或斷線為止
      guint32 cookie = 0;
      int lock_fd = -1;  ///< logind 專用，關閉即釋放
    };

    struct conn_wait_t {
      GMainLoop *loop = nullptr;
      GDBusConnection *conn = nullptr;
      GError *err = nullptr;
      GCancellable *cancel = nullptr;
      bool done = false;
      bool timed_out = false;
    };

    void conn_ready_cb(GObject *, GAsyncResult *res, gpointer userdata) {
      auto *w = static_cast<conn_wait_t *>(userdata);
      w->conn = g_dbus_connection_new_for_address_finish(res, &w->err);
      w->done = true;
      if (w->loop) {
        g_main_loop_quit(w->loop);
      }
    }

    gboolean conn_timeout_cb(gpointer userdata) {
      auto *w = static_cast<conn_wait_t *>(userdata);
      w->timed_out = true;
      if (w->cancel) {
        g_cancellable_cancel(w->cancel);
      }
      if (w->loop) {
        g_main_loop_quit(w->loop);
      }
      return G_SOURCE_REMOVE;
    }

    void close_conn(GDBusConnection *&conn) {
      if (!conn) {
        return;
      }
      if (!g_dbus_connection_is_closed(conn)) {
        g_dbus_connection_close(conn, nullptr, nullptr, nullptr);
      }
      g_object_unref(conn);
      conn = nullptr;
    }

    /// 建立獨立的 D-Bus 連線並設 2 秒逾時（比照 display_wake.cpp §REVIEW-1215 R006，避免卡在預設 25 秒）。
    GDBusConnection *connect_bus(GBusType bus_type, std::string *err_out) {
      GError *addr_err = nullptr;
      gchar *addr = g_dbus_address_get_for_bus_sync(bus_type, nullptr, &addr_err);
      if (!addr) {
        if (err_out) {
          *err_out = addr_err && addr_err->message ? addr_err->message : "no bus address";
        }
        if (addr_err) {
          g_error_free(addr_err);
        }
        return nullptr;
      }

      GMainContext *ctx = g_main_context_new();
      g_main_context_push_thread_default(ctx);
      auto *wait = new conn_wait_t {};
      wait->loop = g_main_loop_new(ctx, FALSE);
      wait->cancel = g_cancellable_new();
      const auto flags = static_cast<GDBusConnectionFlags>(
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION
      );
      g_dbus_connection_new_for_address(addr, flags, nullptr, wait->cancel, conn_ready_cb, wait);
      g_free(addr);

      // 逾時掛在私有 context，避免受到全域預設 context 或托盤主執行緒影響。
      GSource *timeout_src = g_timeout_source_new(static_cast<guint>(k_dbus_timeout_ms));
      g_source_set_callback(timeout_src, conn_timeout_cb, wait, nullptr);
      g_source_attach(timeout_src, ctx);
      g_main_loop_run(wait->loop);
      g_source_destroy(timeout_src);
      g_source_unref(timeout_src);

      if (!wait->done) {
        // 取消後給回呼最多 100 ms 收尾；仍未回來就放棄釋放 wait 結構，避免晚到的回呼踩到已釋放記憶體。
        const auto drain_deadline = std::chrono::steady_clock::now() + 100ms;
        while (!wait->done && std::chrono::steady_clock::now() < drain_deadline) {
          while (g_main_context_iteration(ctx, FALSE)) {
          }
          if (!wait->done) {
            std::this_thread::sleep_for(1ms);
          }
        }
      }
      if (!wait->done) {
        g_main_context_pop_thread_default(ctx);
        if (err_out) {
          *err_out = "connect timed out";
        }
        return nullptr;
      }

      GDBusConnection *conn = wait->conn;
      GError *err = wait->err;
      const bool timed_out = wait->timed_out;
      g_clear_object(&wait->cancel);
      g_main_loop_unref(wait->loop);
      g_main_context_pop_thread_default(ctx);
      g_main_context_unref(ctx);
      delete wait;

      if (!conn) {
        if (err_out) {
          *err_out = timed_out ? "connect timed out" : (err && err->message ? err->message : "connect failed");
        }
        if (err) {
          g_error_free(err);
        }
        return nullptr;
      }

      // 桌面登出導致 session bus 斷線時不可連帶把 server 行程結束。
      g_dbus_connection_set_exit_on_close(conn, FALSE);
      return conn;
    }

    std::string take_error_text(GError *&err) {
      if (!err) {
        return "unknown error";
      }
      std::string msg = err->message ? err->message : "unknown error";
      g_error_free(err);
      err = nullptr;
      return msg;
    }

    bool try_acquire(hold_t &h, std::string *err_summary) {
      std::string err_fd;
      std::string err_gnome;
      std::string err_logind;

      // 1 & 2：session bus（KDE／XFCE 的 PowerManagement，以及 GNOME 的 SessionManager）
      std::string sess_err;
      GDBusConnection *sess = connect_bus(G_BUS_TYPE_SESSION, &sess_err);
      if (sess) {
        GError *e = nullptr;
        GVariant *reply = g_dbus_connection_call_sync(
          sess,
          "org.freedesktop.PowerManagement.Inhibit",
          "/org/freedesktop/PowerManagement/Inhibit",
          "org.freedesktop.PowerManagement.Inhibit",
          "Inhibit",
          g_variant_new("(ss)", k_app_name, k_reason),
          G_VARIANT_TYPE("(u)"),
          G_DBUS_CALL_FLAGS_NONE,
          k_dbus_timeout_ms,
          nullptr,
          &e
        );
        if (reply) {
          guint32 cookie = 0;
          g_variant_get(reply, "(u)", &cookie);
          g_variant_unref(reply);
          h.method = method_e::freedesktop;
          h.conn = sess;
          h.cookie = cookie;
          return true;
        }
        err_fd = take_error_text(e);

        // flags=4：只擋閒置暫停，不擋螢幕關閉。
        reply = g_dbus_connection_call_sync(
          sess,
          "org.gnome.SessionManager",
          "/org/gnome/SessionManager",
          "org.gnome.SessionManager",
          "Inhibit",
          g_variant_new("(susu)", k_app_name, static_cast<guint32>(0), k_reason, static_cast<guint32>(4)),
          G_VARIANT_TYPE("(u)"),
          G_DBUS_CALL_FLAGS_NONE,
          k_dbus_timeout_ms,
          nullptr,
          &e
        );
        if (reply) {
          guint32 cookie = 0;
          g_variant_get(reply, "(u)", &cookie);
          g_variant_unref(reply);
          h.method = method_e::gnome;
          h.conn = sess;
          h.cookie = cookie;
          return true;
        }
        err_gnome = take_error_text(e);
        close_conn(sess);
      } else {
        err_fd = sess_err;
        err_gnome = sess_err;
      }

      // 3：system bus 的 logind（沒有桌面環境或 session bus 不可用時）
      std::string sys_err;
      GDBusConnection *sys = connect_bus(G_BUS_TYPE_SYSTEM, &sys_err);
      if (sys) {
        GError *e = nullptr;
        GUnixFDList *out_fds = nullptr;
        GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(
          sys,
          "org.freedesktop.login1",
          "/org/freedesktop/login1",
          "org.freedesktop.login1.Manager",
          "Inhibit",
          g_variant_new("(ssss)", "idle", k_app_name, k_reason, "block"),
          G_VARIANT_TYPE("(h)"),
          G_DBUS_CALL_FLAGS_NONE,
          k_dbus_timeout_ms,
          nullptr,
          &out_fds,
          nullptr,
          &e
        );
        if (reply && out_fds) {
          gint32 fd_idx = 0;
          g_variant_get(reply, "(h)", &fd_idx);
          GError *fd_err = nullptr;
          const int fd = g_unix_fd_list_get(out_fds, fd_idx, &fd_err);
          g_variant_unref(reply);
          g_object_unref(out_fds);
          // logind 靠回傳的 fd 維持抑制，不需繼續持有 system bus 連線。
          close_conn(sys);
          if (fd >= 0) {
            if (fd_err) {
              g_error_free(fd_err);
            }
            h.method = method_e::logind;
            h.lock_fd = fd;
            return true;
          }
          err_logind = take_error_text(fd_err);
        } else {
          if (reply) {
            g_variant_unref(reply);
          }
          if (out_fds) {
            g_object_unref(out_fds);
          }
          err_logind = take_error_text(e);
          close_conn(sys);
        }
      } else {
        err_logind = sys_err;
      }

      if (err_summary) {
        *err_summary = "PowerManagement=(" + err_fd + "), GNOME=(" + err_gnome + "), logind=(" + err_logind + ")";
      }
      return false;
    }

    void release_hold(hold_t &h) {
      if (h.method == method_e::freedesktop) {
        if (h.conn && !g_dbus_connection_is_closed(h.conn)) {
          GError *e = nullptr;
          GVariant *reply = g_dbus_connection_call_sync(
            h.conn,
            "org.freedesktop.PowerManagement.Inhibit",
            "/org/freedesktop/PowerManagement/Inhibit",
            "org.freedesktop.PowerManagement.Inhibit",
            "UnInhibit",
            g_variant_new("(u)", h.cookie),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            k_dbus_timeout_ms,
            nullptr,
            &e
          );
          if (reply) {
            g_variant_unref(reply);
          }
          if (e) {
            g_error_free(e);
          }
        }
        close_conn(h.conn);
      } else if (h.method == method_e::gnome) {
        if (h.conn && !g_dbus_connection_is_closed(h.conn)) {
          GError *e = nullptr;
          GVariant *reply = g_dbus_connection_call_sync(
            h.conn,
            "org.gnome.SessionManager",
            "/org/gnome/SessionManager",
            "org.gnome.SessionManager",
            "Uninhibit",
            g_variant_new("(u)", h.cookie),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            k_dbus_timeout_ms,
            nullptr,
            &e
          );
          if (reply) {
            g_variant_unref(reply);
          }
          if (e) {
            g_error_free(e);
          }
        }
        close_conn(h.conn);
      } else if (h.method == method_e::logind) {
        if (h.lock_fd >= 0) {
          close(h.lock_fd);
          h.lock_fd = -1;
        }
      }
      h.cookie = 0;
      h.method = method_e::none;
    }

    // §MEDIA-AWAKE：行程活著就一直在（與 Windows awake() 相同，收站時行程結束會自動收回連線與 fd）。
    struct worker_t {
      std::mutex mu;
      std::condition_variable cv;
      bool started = false;
      bool want_check = false;
      keep_awake_policy::state_t policy;
      hold_t hold;  ///< 只由工作執行緒獨佔存取
    };

    worker_t &worker() {
      static auto *w = new worker_t;
      return *w;
    }

    void worker_loop() {
      platf::set_thread_name("keep_awake");
      auto &w = worker();
      std::unique_lock lk(w.mu);
      for (;;) {
        const bool conn_lost = (w.hold.method == method_e::freedesktop || w.hold.method == method_e::gnome) &&
                               w.hold.conn &&
                               g_dbus_connection_is_closed(w.hold.conn);
        const auto act = w.policy.next_action(keep_awake_policy::clock::now(), conn_lost);
        if (conn_lost) {
          hold_t dead = w.hold;
          w.hold = {};
          lk.unlock();
          close_conn(dead.conn);
          // 抑制已經跟著連線消失；不會馬上重新取得的要印出來，on 與 released 才成對
          if (act != keep_awake_policy::action_e::acquire) {
            BOOST_LOG(info) << "[VIPLE-MEDIA] keep-awake released: the desktop session's connection closed"sv;
          }
          lk.lock();
          continue;
        }
        if (act == keep_awake_policy::action_e::acquire) {
          hold_t acquired;
          std::string err_summary;
          lk.unlock();
          const bool ok = try_acquire(acquired, &err_summary);
          lk.lock();
          if (ok) {
            w.hold = acquired;
            w.policy.on_acquired();
            BOOST_LOG(info) << "[VIPLE-MEDIA] keep-awake on: the system will not sleep from being idle while a client uses the menus, streams or plays videos (via "sv
                            << method_name(w.hold.method) << ')';
          } else if (w.policy.on_acquire_failed(keep_awake_policy::clock::now())) {
            BOOST_LOG(warning) << "[VIPLE-MEDIA] keep-awake unavailable: "sv << err_summary;
          }
          continue;
        }
        if (act == keep_awake_policy::action_e::release) {
          hold_t old = w.hold;
          w.hold = {};
          const char *via = method_name(old.method);
          lk.unlock();
          release_hold(old);
          lk.lock();
          w.policy.on_released();
          BOOST_LOG(info) << "[VIPLE-MEDIA] keep-awake released: no client has used the menus, streamed or played videos for a while (via "sv
                          << via << ')';
          continue;
        }
        w.want_check = false;
        if (w.policy.held) {
          w.cv.wait_until(lk, w.policy.until, [&] {
            return w.want_check;
          });
        } else {
          w.cv.wait(lk, [&] {
            return w.want_check;
          });
        }
      }
    }
  }  // namespace

  void keep_awake(int minutes) {
    auto &w = worker();
    {
      std::lock_guard lk(w.mu);
      w.policy.extend(keep_awake_policy::clock::now(), minutes);
      w.want_check = true;
      if (!w.started) {
        w.started = true;
        std::thread(worker_loop).detach();
      }
    }
    w.cv.notify_one();
  }

}  // namespace platf::linux_keep_awake
