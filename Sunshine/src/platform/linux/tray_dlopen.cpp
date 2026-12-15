/**
 * @file src/platform/linux/tray_dlopen.cpp
 * @brief 可攜版的系統匣與桌面通知。執行期 dlopen GTK3、ayatana-appindicator（或 libappindicator）與 libnotify。
 *
 * 不 include 那些函式庫的標頭，函式指標一律 void* 再轉型，所以建置機不必裝開發套件，
 * NEEDED 也不會出現 gtk／ayatana／appindicator／notify。找不到或少符號就停用並記一行 log。
 * 行為對齊 third-party/tray/src/tray_linux.c，但不改那個檔。g_signal_connect 是巨集，這裡改呼叫 g_signal_connect_data。
 */
#include "third-party/tray/src/tray.h"

#include "src/logging.h"

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>

namespace {
  constexpr int kGtkWindowToplevel = 0;
  constexpr int kGdkWindowTypeHintPopupMenu = 9;
  constexpr int kGdkGravityNorthWest = 1;
  constexpr int kAppIndicatorCategoryApplicationStatus = 0;
  constexpr int kAppIndicatorStatusPassive = 0;
  constexpr int kAppIndicatorStatusActive = 1;
  constexpr int kGSourceRemove = 0;
  constexpr int kGConnectDefault = 0;

  using GtkInitCheckFn = int (*)(int *, char ***);
  using GtkWidgetNewFn = void *(*)();
  using GtkWidgetLabelFn = void *(*)(const char *);
  using GtkMenuItemSetSubmenuFn = void (*)(void *, void *);
  using GtkCheckSetActiveFn = void (*)(void *, int);
  using GtkWidgetSensitiveFn = void (*)(void *, int);
  using GtkWidgetShowFn = void (*)(void *);
  using GtkMenuShellAppendFn = void (*)(void *, void *);
  using GtkMainIterDoFn = int (*)(int);
  using GtkEventsPendingFn = int (*)();
  using GtkMainIterFn = int (*)();
  using GtkMenuPopdownFn = void (*)(void *);
  using GtkWindowNewFn = void *(*)(int);
  using GtkWindowTypeHintFn = void (*)(void *, int);
  using GtkWindowBoolFn = void (*)(void *, int);
  using GtkWindowMoveFn = void (*)(void *, int, int);
  using GtkWindowResizeFn = void (*)(void *, int, int);
  using GtkWidgetDestroyFn = void (*)(void *);
  using GtkCheckVersionFn = const char *(*)(unsigned, unsigned, unsigned);
  using GtkWidgetGetWindowFn = void *(*)(void *);
  using GtkMenuPopupAtRectFn = void (*)(void *, void *, const int *, int, int, void *);
  using GtkMenuPopupFn = void (*)(void *, void *, void *, void *, void *, unsigned, unsigned);
  using GtkEventTimeFn = unsigned (*)();

  using NotifyInitFn = int (*)(const char *);
  using NotifyIsInittedFn = int (*)();
  using NotifyUninitFn = void (*)();
  using NotifyNewFn = void *(*)(const char *, const char *, const char *);
  using NotifyShowFn = int (*)(void *, void *);
  using NotifyCloseFn = int (*)(void *, void *);
  using NotifyActionCb = void (*)(void *, char *, void *);
  using NotifyAddActionFn = void (*)(void *, const char *, const char *, NotifyActionCb, void *, void *);
  using NotifyGetTypeFn = unsigned long (*)();

  using IndicatorNewFn = void *(*)(const char *, const char *, int);
  using IndicatorSetStatusFn = void (*)(void *, int);
  using IndicatorSetIconFn = void (*)(void *, const char *, const char *);
  using IndicatorSetMenuFn = void (*)(void *, void *);
  using IndicatorGetTypeFn = unsigned long (*)();

  using GObjectRefFn = void *(*)(void *);
  using GObjectUnrefFn = void (*)(void *);
  using GSignalConnectDataFn = unsigned long (*)(void *, const char *, void (*)(), void *, void *, int);
  using GMainIsOwnerFn = int (*)(void *);
  using GMainDefaultFn = void *(*)();
  using GIdleAddFn = unsigned (*)(int (*)(void *), void *);
  using GTypeCheckFn = int (*)(void *, unsigned long);

  struct TrayApi {
    void *gtk = nullptr;
    void *indicator_lib = nullptr;
    void *notify_lib = nullptr;
    const char *gtk_soname = nullptr;
    const char *indicator_soname = nullptr;
    const char *notify_soname = nullptr;

    GtkInitCheckFn gtk_init_check = nullptr;
    GtkWidgetNewFn gtk_menu_new = nullptr;
    GtkWidgetNewFn gtk_separator_menu_item_new = nullptr;
    GtkWidgetLabelFn gtk_menu_item_new_with_label = nullptr;
    GtkMenuItemSetSubmenuFn gtk_menu_item_set_submenu = nullptr;
    GtkWidgetLabelFn gtk_check_menu_item_new_with_label = nullptr;
    GtkCheckSetActiveFn gtk_check_menu_item_set_active = nullptr;
    GtkWidgetSensitiveFn gtk_widget_set_sensitive = nullptr;
    GtkWidgetShowFn gtk_widget_show = nullptr;
    GtkMenuShellAppendFn gtk_menu_shell_append = nullptr;
    GtkMainIterDoFn gtk_main_iteration_do = nullptr;
    GtkEventsPendingFn gtk_events_pending = nullptr;
    GtkMainIterFn gtk_main_iteration = nullptr;
    GtkMenuPopdownFn gtk_menu_popdown = nullptr;
    GtkWindowNewFn gtk_window_new = nullptr;
    GtkWindowTypeHintFn gtk_window_set_type_hint = nullptr;
    GtkWindowBoolFn gtk_window_set_decorated = nullptr;
    GtkWindowBoolFn gtk_window_set_skip_taskbar_hint = nullptr;
    GtkWindowBoolFn gtk_window_set_skip_pager_hint = nullptr;
    GtkWindowMoveFn gtk_window_move = nullptr;
    GtkWindowResizeFn gtk_window_resize = nullptr;
    GtkWidgetDestroyFn gtk_widget_destroy = nullptr;
    GtkCheckVersionFn gtk_check_version = nullptr;
    GtkWidgetGetWindowFn gtk_widget_get_window = nullptr;
    GtkMenuPopupAtRectFn gtk_menu_popup_at_rect = nullptr;
    GtkMenuPopupFn gtk_menu_popup = nullptr;
    GtkEventTimeFn gtk_get_current_event_time = nullptr;

    NotifyInitFn notify_init = nullptr;
    NotifyIsInittedFn notify_is_initted = nullptr;
    NotifyUninitFn notify_uninit = nullptr;
    NotifyNewFn notify_notification_new = nullptr;
    NotifyShowFn notify_notification_show = nullptr;
    NotifyCloseFn notify_notification_close = nullptr;
    NotifyAddActionFn notify_notification_add_action = nullptr;
    NotifyGetTypeFn notify_notification_get_type = nullptr;

    IndicatorNewFn app_indicator_new = nullptr;
    IndicatorSetStatusFn app_indicator_set_status = nullptr;
    IndicatorSetIconFn app_indicator_set_icon_full = nullptr;
    IndicatorSetMenuFn app_indicator_set_menu = nullptr;
    IndicatorGetTypeFn app_indicator_get_type = nullptr;

    GObjectRefFn g_object_ref = nullptr;
    GObjectUnrefFn g_object_unref = nullptr;
    GSignalConnectDataFn g_signal_connect_data = nullptr;
    GMainIsOwnerFn g_main_context_is_owner = nullptr;
    GMainDefaultFn g_main_context_default = nullptr;
    GIdleAddFn g_idle_add = nullptr;
    GTypeCheckFn g_type_check_instance_is_a = nullptr;

    bool ready = false;
  };

  TrayApi g_api;
  unsigned long g_seq = 0;
  bool g_async_pending = false;
  bool g_async_exited = false;  // §REVIEW-1213 U057#2：tray_exit 之後的 tray_update 直接返回（受 g_async_mu 保護）
  pthread_cond_t g_async_cv = PTHREAD_COND_INITIALIZER;
  pthread_mutex_t g_async_mu = PTHREAD_MUTEX_INITIALIZER;

  void *g_indicator = nullptr;
  int g_loop_result = 0;
  void *g_notification = nullptr;
  void *g_menu = nullptr;
  void *g_popup = nullptr;
  void *g_anchor = nullptr;

  bool is_indicator(void *obj) {
    if (obj == nullptr || g_api.app_indicator_get_type == nullptr || g_api.g_type_check_instance_is_a == nullptr) {
      return false;
    }
    return g_api.g_type_check_instance_is_a(obj, g_api.app_indicator_get_type()) != 0;
  }

  bool is_notification(void *obj) {
    if (obj == nullptr || g_api.notify_notification_get_type == nullptr || g_api.g_type_check_instance_is_a == nullptr) {
      return false;
    }
    return g_api.g_type_check_instance_is_a(obj, g_api.notify_notification_get_type()) != 0;
  }

  template<typename T>
  bool load_sym(void *handle, const char *name, T &out, const char *&missing) {
    if (missing != nullptr) {
      return false;
    }
    out = reinterpret_cast<T>(dlsym(handle, name));
    if (out == nullptr) {
      missing = name;
      return false;
    }
    return true;
  }

  void close_libs() {
    if (g_api.notify_lib != nullptr) {
      dlclose(g_api.notify_lib);
    }
    if (g_api.indicator_lib != nullptr) {
      dlclose(g_api.indicator_lib);
    }
    if (g_api.gtk != nullptr) {
      dlclose(g_api.gtk);
    }
    g_api = TrayApi {};
  }

  // 三個函式庫與符號都齊才算就緒。缺任何一個就卸載並只記一行。
  bool ensure_api() {
    if (g_api.ready) {
      return true;
    }
    const char *missing = nullptr;
    g_api.gtk_soname = "libgtk-3.so.0";
    g_api.gtk = dlopen(g_api.gtk_soname, RTLD_NOW | RTLD_GLOBAL);
    if (g_api.gtk == nullptr) {
      BOOST_LOG(warning) << "[VIPLE-TRAY] tray disabled: " << g_api.gtk_soname << " not found";
      g_api = TrayApi {};
      return false;
    }

    g_api.indicator_soname = "libayatana-appindicator3.so.1";
    g_api.indicator_lib = dlopen(g_api.indicator_soname, RTLD_NOW | RTLD_GLOBAL);
    if (g_api.indicator_lib == nullptr) {
      g_api.indicator_soname = "libappindicator3.so.1";
      g_api.indicator_lib = dlopen(g_api.indicator_soname, RTLD_NOW | RTLD_GLOBAL);
    }
    if (g_api.indicator_lib == nullptr) {
      BOOST_LOG(warning) << "[VIPLE-TRAY] tray disabled: libayatana-appindicator3.so.1 and libappindicator3.so.1 not found";
      close_libs();
      return false;
    }

    g_api.notify_soname = "libnotify.so.4";
    g_api.notify_lib = dlopen(g_api.notify_soname, RTLD_NOW | RTLD_GLOBAL);
    if (g_api.notify_lib == nullptr) {
      BOOST_LOG(warning) << "[VIPLE-TRAY] tray disabled: " << g_api.notify_soname << " not found";
      close_libs();
      return false;
    }

    void *glib = RTLD_DEFAULT;
    load_sym(g_api.gtk, "gtk_init_check", g_api.gtk_init_check, missing);
    load_sym(g_api.gtk, "gtk_menu_new", g_api.gtk_menu_new, missing);
    load_sym(g_api.gtk, "gtk_separator_menu_item_new", g_api.gtk_separator_menu_item_new, missing);
    load_sym(g_api.gtk, "gtk_menu_item_new_with_label", g_api.gtk_menu_item_new_with_label, missing);
    load_sym(g_api.gtk, "gtk_menu_item_set_submenu", g_api.gtk_menu_item_set_submenu, missing);
    load_sym(g_api.gtk, "gtk_check_menu_item_new_with_label", g_api.gtk_check_menu_item_new_with_label, missing);
    load_sym(g_api.gtk, "gtk_check_menu_item_set_active", g_api.gtk_check_menu_item_set_active, missing);
    load_sym(g_api.gtk, "gtk_widget_set_sensitive", g_api.gtk_widget_set_sensitive, missing);
    load_sym(g_api.gtk, "gtk_widget_show", g_api.gtk_widget_show, missing);
    load_sym(g_api.gtk, "gtk_menu_shell_append", g_api.gtk_menu_shell_append, missing);
    load_sym(g_api.gtk, "gtk_main_iteration_do", g_api.gtk_main_iteration_do, missing);
    load_sym(g_api.gtk, "gtk_events_pending", g_api.gtk_events_pending, missing);
    load_sym(g_api.gtk, "gtk_main_iteration", g_api.gtk_main_iteration, missing);
    load_sym(g_api.gtk, "gtk_menu_popdown", g_api.gtk_menu_popdown, missing);
    load_sym(g_api.gtk, "gtk_window_new", g_api.gtk_window_new, missing);
    load_sym(g_api.gtk, "gtk_window_set_type_hint", g_api.gtk_window_set_type_hint, missing);
    load_sym(g_api.gtk, "gtk_window_set_decorated", g_api.gtk_window_set_decorated, missing);
    load_sym(g_api.gtk, "gtk_window_set_skip_taskbar_hint", g_api.gtk_window_set_skip_taskbar_hint, missing);
    load_sym(g_api.gtk, "gtk_window_set_skip_pager_hint", g_api.gtk_window_set_skip_pager_hint, missing);
    load_sym(g_api.gtk, "gtk_window_move", g_api.gtk_window_move, missing);
    load_sym(g_api.gtk, "gtk_window_resize", g_api.gtk_window_resize, missing);
    load_sym(g_api.gtk, "gtk_widget_destroy", g_api.gtk_widget_destroy, missing);
    load_sym(g_api.gtk, "gtk_check_version", g_api.gtk_check_version, missing);
    load_sym(g_api.gtk, "gtk_widget_get_window", g_api.gtk_widget_get_window, missing);
    // §REVIEW-1215 R008：gtk_menu_popup_at_rect 是 GTK 3.22 才有的選用符號，缺少時仍可走 gtk_menu_popup 後備路徑。
    g_api.gtk_menu_popup_at_rect = reinterpret_cast<GtkMenuPopupAtRectFn>(dlsym(g_api.gtk, "gtk_menu_popup_at_rect"));
    load_sym(g_api.gtk, "gtk_menu_popup", g_api.gtk_menu_popup, missing);
    load_sym(g_api.gtk, "gtk_get_current_event_time", g_api.gtk_get_current_event_time, missing);

    load_sym(g_api.notify_lib, "notify_init", g_api.notify_init, missing);
    load_sym(g_api.notify_lib, "notify_is_initted", g_api.notify_is_initted, missing);
    load_sym(g_api.notify_lib, "notify_uninit", g_api.notify_uninit, missing);
    load_sym(g_api.notify_lib, "notify_notification_new", g_api.notify_notification_new, missing);
    load_sym(g_api.notify_lib, "notify_notification_show", g_api.notify_notification_show, missing);
    load_sym(g_api.notify_lib, "notify_notification_close", g_api.notify_notification_close, missing);
    load_sym(g_api.notify_lib, "notify_notification_add_action", g_api.notify_notification_add_action, missing);
    load_sym(g_api.notify_lib, "notify_notification_get_type", g_api.notify_notification_get_type, missing);

    load_sym(g_api.indicator_lib, "app_indicator_new", g_api.app_indicator_new, missing);
    load_sym(g_api.indicator_lib, "app_indicator_set_status", g_api.app_indicator_set_status, missing);
    load_sym(g_api.indicator_lib, "app_indicator_set_icon_full", g_api.app_indicator_set_icon_full, missing);
    load_sym(g_api.indicator_lib, "app_indicator_set_menu", g_api.app_indicator_set_menu, missing);
    load_sym(g_api.indicator_lib, "app_indicator_get_type", g_api.app_indicator_get_type, missing);

    load_sym(glib, "g_object_ref", g_api.g_object_ref, missing);
    load_sym(glib, "g_object_unref", g_api.g_object_unref, missing);
    load_sym(glib, "g_signal_connect_data", g_api.g_signal_connect_data, missing);
    load_sym(glib, "g_main_context_is_owner", g_api.g_main_context_is_owner, missing);
    load_sym(glib, "g_main_context_default", g_api.g_main_context_default, missing);
    load_sym(glib, "g_idle_add", g_api.g_idle_add, missing);
    load_sym(glib, "g_type_check_instance_is_a", g_api.g_type_check_instance_is_a, missing);

    if (missing != nullptr) {
      BOOST_LOG(warning) << "[VIPLE-TRAY] tray disabled: missing symbol " << missing;
      close_libs();
      return false;
    }
    g_api.ready = true;
    BOOST_LOG(info) << "[VIPLE-TRAY] tray libraries loaded: " << g_api.gtk_soname << ", " << g_api.indicator_soname << ", " << g_api.notify_soname;
    return true;
  }

  void menu_cb(void *item, void *data) {
    (void) item;
    auto *m = static_cast<struct tray_menu *>(data);
    if (m != nullptr && m->cb != nullptr) {
      m->cb(m);
    }
  }

  void *build_menu(struct tray_menu *m) {
    void *menu = g_api.gtk_menu_new();
    for (; m != nullptr && m->text != nullptr; m++) {
      void *item;
      if (std::strcmp(m->text, "-") == 0) {
        item = g_api.gtk_separator_menu_item_new();
      }
      else {
        if (m->submenu != nullptr) {
          item = g_api.gtk_menu_item_new_with_label(m->text);
          g_api.gtk_menu_item_set_submenu(item, build_menu(m->submenu));
        }
        else if (m->checkbox) {
          item = g_api.gtk_check_menu_item_new_with_label(m->text);
          g_api.gtk_check_menu_item_set_active(item, m->checked ? 1 : 0);
        }
        else {
          item = g_api.gtk_menu_item_new_with_label(m->text);
        }
        g_api.gtk_widget_set_sensitive(item, m->disabled ? 0 : 1);
        if (m->cb != nullptr) {
          g_api.g_signal_connect_data(item, "activate", reinterpret_cast<void (*)()>(menu_cb), m, nullptr, kGConnectDefault);
        }
      }
      g_api.gtk_widget_show(item);
      g_api.gtk_menu_shell_append(menu, item);
    }
    return menu;
  }

  // §REVIEW-1213 U057#1：舊選單延到 idle 才放掉。
  int unref_idle(void *obj) {
    g_api.g_object_unref(obj);
    return kGSourceRemove;
  }

  int tray_update_internal(void *user_data) {
    auto *tray = static_cast<struct tray *>(user_data);
    if (g_indicator != nullptr && is_indicator(g_indicator)) {
      g_api.app_indicator_set_icon_full(g_indicator, tray->icon, tray->icon);
      void *menu = build_menu(tray->menu);
      // §REVIEW-1213 U057#1：選單 activate 回呼裡也會走到這裡（托盤執行緒是 main context 的 owner，
      // 直接套用不排隊）。app_indicator_set_menu 會放掉 indicator 持有的舊選單參照，這裡再 unref
      // 一次，舊 GtkMenu 就在自己的 menu item 還沒從 activate 返回時被終結。先多留一份參照，
      // 到 idle（回到 main loop、activate 已返回）才放掉。
      void *old_menu = g_menu;
      if (old_menu != nullptr) {
        g_api.g_object_ref(old_menu);
      }
      g_api.app_indicator_set_menu(g_indicator, menu);
      if (g_menu != nullptr) {
        g_api.g_object_unref(g_menu);
      }
      if (old_menu != nullptr) {
        g_api.g_idle_add(unref_idle, old_menu);
      }
      g_menu = menu;
      g_api.g_object_ref(g_menu);
    }
    if (tray->notification_text != nullptr && tray->notification_text[0] != '\0' && g_api.notify_is_initted()) {
      if (g_notification != nullptr && is_notification(g_notification)) {
        g_api.notify_notification_close(g_notification, nullptr);
        g_api.g_object_unref(g_notification);
      }
      const char *icon = tray->notification_icon != nullptr ? tray->notification_icon : tray->icon;
      g_notification = g_api.notify_notification_new(tray->notification_title, tray->notification_text, icon);
      if (g_notification != nullptr && is_notification(g_notification)) {
        if (tray->notification_cb != nullptr) {
          g_api.notify_notification_add_action(
            g_notification,
            "default",
            "Default",
            reinterpret_cast<NotifyActionCb>(tray->notification_cb),
            nullptr,
            nullptr
          );
        }
        g_api.notify_notification_show(g_notification, nullptr);
      }
    }

    pthread_mutex_lock(&g_async_mu);
    g_async_pending = false;
    pthread_cond_broadcast(&g_async_cv);
    pthread_mutex_unlock(&g_async_mu);
    return kGSourceRemove;
  }

  void popup_menu(void *menu) {
    if (menu == nullptr) {
      return;
    }
    if (g_popup != nullptr) {
      g_api.gtk_menu_popdown(g_popup);
      g_popup = nullptr;
    }
    if (g_anchor != nullptr) {
      g_api.gtk_widget_destroy(g_anchor);
      g_anchor = nullptr;
    }

    void *anchor = g_api.gtk_window_new(kGtkWindowToplevel);
    if (anchor != nullptr) {
      g_api.gtk_window_set_type_hint(anchor, kGdkWindowTypeHintPopupMenu);
      g_api.gtk_window_set_decorated(anchor, 0);
      g_api.gtk_window_set_skip_taskbar_hint(anchor, 1);
      g_api.gtk_window_set_skip_pager_hint(anchor, 1);
      g_api.gtk_window_move(anchor, 100, 100);
      g_api.gtk_window_resize(anchor, 1, 1);
      g_api.gtk_widget_show(anchor);
      g_anchor = anchor;

      while (g_api.gtk_events_pending()) {
        g_api.gtk_main_iteration();
      }

      if (g_api.gtk_check_version(3, 22, 0) == nullptr && g_api.gtk_menu_popup_at_rect != nullptr) {
        void *gdk_window = g_api.gtk_widget_get_window(anchor);
        if (gdk_window != nullptr) {
          int rect[4] = {0, 0, 1, 1};
          g_api.gtk_menu_popup_at_rect(menu, gdk_window, rect, kGdkGravityNorthWest, kGdkGravityNorthWest, nullptr);
        }
        else {
          g_api.gtk_menu_popup(menu, nullptr, nullptr, nullptr, nullptr, 0, g_api.gtk_get_current_event_time());
        }
      }
      else {
        g_api.gtk_menu_popup(menu, nullptr, nullptr, nullptr, nullptr, 0, g_api.gtk_get_current_event_time());
      }
      g_popup = menu;
    }
    else {
      g_api.gtk_menu_popup(menu, nullptr, nullptr, nullptr, nullptr, 0, g_api.gtk_get_current_event_time());
      g_popup = menu;
    }
  }

  int tray_exit_internal(void *user_data) {
    (void) user_data;
    if (g_notification != nullptr && is_notification(g_notification)) {
      // §REVIEW-1215 R008：close 失敗時通知物件仍歸我們所有，要無條件 unref，不能只在 close 成功時釋放。
      void *notification = g_notification;
      g_notification = nullptr;
      g_api.notify_notification_close(notification, nullptr);
      g_api.g_object_unref(notification);
    }
    if (g_popup != nullptr) {
      g_api.gtk_menu_popdown(g_popup);
      g_popup = nullptr;
    }
    if (g_menu != nullptr) {
      g_api.g_object_unref(g_menu);
      g_menu = nullptr;
    }
    if (g_anchor != nullptr) {
      g_api.gtk_widget_destroy(g_anchor);
      g_anchor = nullptr;
    }
    if (g_indicator != nullptr) {
      g_api.app_indicator_set_status(g_indicator, kAppIndicatorStatusPassive);
      g_api.g_object_unref(g_indicator);
      g_indicator = nullptr;
    }
    if (g_api.notify_uninit != nullptr) {
      g_api.notify_uninit();
    }
    return kGSourceRemove;
  }
}  // namespace

extern "C" {

void tray_update(struct tray *tray);

int tray_init(struct tray *tray) {
  if (!ensure_api()) {
    return -1;
  }
  // 沒有顯示環境時 GTK 回傳失敗。函式庫已載入，這一行跟上面的 loaded 是不同路徑。
  if (g_api.gtk_init_check(nullptr, nullptr) == 0) {
    BOOST_LOG(warning) << "[VIPLE-TRAY] tray disabled: GTK could not open a display";
    return -1;
  }
  if (g_indicator != nullptr) {
    g_api.g_object_unref(g_indicator);
    g_indicator = nullptr;
  }
  g_loop_result = 0;
  g_api.notify_init("tray-icon");

  char appindicator_id[64];
  g_seq++;
  std::snprintf(appindicator_id, sizeof(appindicator_id), "trayid%ld%lu", static_cast<long>(getpid()), g_seq);
  g_indicator = g_api.app_indicator_new(appindicator_id, tray->icon, kAppIndicatorCategoryApplicationStatus);
  if (g_indicator == nullptr || !is_indicator(g_indicator)) {
    return -1;
  }
  g_api.app_indicator_set_status(g_indicator, kAppIndicatorStatusActive);
  // §REVIEW-1215 R008：初始化就在托盤執行緒上，直接套用即可，不必經 main loop 排隊。
  tray_update_internal(tray);
  return 0;
}

int tray_loop(int blocking) {
  if (!g_api.ready) {
    return -1;
  }
  g_api.gtk_main_iteration_do(blocking);
  return g_loop_result;
}

void tray_update(struct tray *tray) {
  if (!g_api.ready) {
    return;
  }
  if (g_api.g_main_context_is_owner(g_api.g_main_context_default())) {
    tray_update_internal(tray);
    return;
  }
  pthread_mutex_lock(&g_async_mu);
  while (g_async_pending && !g_async_exited) {
    pthread_cond_wait(&g_async_cv, &g_async_mu);
  }
  if (g_async_exited) {
    // §REVIEW-1213 U057#2：托盤 loop 已停，排進去的 idle 不會再跑，不要再等
    pthread_mutex_unlock(&g_async_mu);
    return;
  }
  g_async_pending = true;
  pthread_mutex_unlock(&g_async_mu);

  // §REVIEW-1215 R008：g_main_context_invoke() 在 context 沒被其他執行緒擁有時會在呼叫端執行；
  // 改用 g_idle_add 一律交給托盤執行緒的 main loop 處理 GTK／libnotify。
  g_api.g_idle_add(tray_update_internal, tray);

  pthread_mutex_lock(&g_async_mu);
  while (g_async_pending) {
    pthread_cond_wait(&g_async_cv, &g_async_mu);
  }
  pthread_mutex_unlock(&g_async_mu);
}

void tray_show_menu(void) {
  if (!g_api.ready) {
    return;
  }
  popup_menu(g_menu);
}

void tray_exit(void) {
  if (!g_api.ready) {
    return;
  }
  // §REVIEW-1213 U057#2：托盤執行緒自己呼叫時（「Quit」選單 → raise(SIGINT) → 訊號處理常式
  // → end_tray 就在這條執行緒上）不能等 g_async_pending：那個旗標要托盤執行緒回到 main loop
  // 跑 idle 才會清，等下去就自己卡死自己。改成直接收尾，並叫醒還在等更新的背景執行緒
  // （tray 結構是靜態的，排著的 idle 之後就算跑到，tray_update_internal 也會因 indicator 已清掉而跳過）。
  if (g_api.g_main_context_is_owner(g_api.g_main_context_default())) {
    g_loop_result = -1;
    tray_exit_internal(nullptr);
    pthread_mutex_lock(&g_async_mu);
    g_async_exited = true;
    g_async_pending = false;
    pthread_cond_broadcast(&g_async_cv);
    pthread_mutex_unlock(&g_async_mu);
    return;
  }
  pthread_mutex_lock(&g_async_mu);
  while (g_async_pending) {
    pthread_cond_wait(&g_async_cv, &g_async_mu);
  }
  g_async_exited = true;  // §REVIEW-1213 U057#2
  pthread_mutex_unlock(&g_async_mu);

  g_loop_result = -1;
  // §REVIEW-1215 R008：同上，用 g_idle_add 確保 tray_exit_internal 在托盤執行緒而非呼叫端執行緒執行。
  g_api.g_idle_add(tray_exit_internal, nullptr);
}

}  // extern "C"
