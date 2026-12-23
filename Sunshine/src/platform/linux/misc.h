/**
 * @file src/platform/linux/misc.h
 * @brief Miscellaneous declarations for Linux.
 */
#pragma once

// standard includes
#include <string>
#include <unistd.h>
#include <vector>

// local includes
#include "src/platform/linux/env_sanitize.h"
#include "src/utility.h"

KITTY_USING_MOVE_T(file_t, int, -1, {
  if (el >= 0) {
    close(el);
  }
});

enum class window_system_e {
  NONE,  ///< No window system
  X11,  ///< X11
  WAYLAND,  ///< Wayland
};

extern window_system_e window_system;

namespace platf::probe_identity {
  struct result_t;

  /// §PROBE-CACHE-2D：各擷取後端的 probe_adapter_identity() 共用：寫 log、回身分字串（空＝這次的探測結果不快取）
  std::string report(const result_t &r);
}  // namespace platf::probe_identity

#ifdef __linux__
namespace platf {
  /// 清掉 ambient capabilities。permitted 留著，優先權仍可在行程內暫時拉起 effective。
  void clear_ambient_caps();

  /// 只給 exec 自己之前用。ambient 清掉之後，沒有 file capability 的 exec 會丟掉 permitted。
  /// 主執行緒在 main() 開頭已丟掉 CAP_SYS_ADMIN（見 drop_elevated_privileges），這裡只補得回 CAP_SYS_NICE；
  /// 新行程的 CAP_SYS_ADMIN 來自執行檔的 file capability（setcap）。
  void raise_ambient_for_reexec();

  /**
   * @brief 呼叫這條執行緒是否持有 CAP_SYS_ADMIN（all_caps 時另含 CAP_SYS_NICE）的 effective 或 permitted。
   *
   * Linux 的 capability 是每條執行緒各自一份；新執行緒繼承建立它那條執行緒當時的集合。依上游 Sunshine ecba5c3c。
   *
   * @param all_caps true：檢查 CAP_SYS_ADMIN 與 CAP_SYS_NICE；false：只檢查 CAP_SYS_ADMIN。
   */
  bool has_elevated_privileges(bool all_caps);

  /**
   * @brief 從呼叫這條執行緒的 effective 與 permitted 移除 CAP_SYS_ADMIN（all_caps 時另含 CAP_SYS_NICE）。
   *
   * 不可逆。與上游不同，這裡不設 PR_SET_DUMPABLE（portal 路徑在 finalize_portal_security() 自己設）。
   *
   * 不寫 log（main() 開頭 logging 還沒起來時也會呼叫），由呼叫端依回傳值記錄。
   *
   * @param all_caps true：兩者都移除；false：只移除 CAP_SYS_ADMIN，保留 EGL 高優先權 context 要用的 CAP_SYS_NICE。
   * @return cap_set_proc 成功回 true。
   */
  bool drop_elevated_privileges(bool all_caps);

  /**
   * @brief main() 開頭由主執行緒呼叫：有 CAP_SYS_ADMIN 時先 fork 出 DRM 小行程（drm_broker.h），再讓主執行緒丟掉
   *        CAP_SYS_ADMIN（保留 CAP_SYS_NICE）。小行程開不起來也照樣丟掉。
   *
   * 之後這個行程的執行緒都不帶 CAP_SYS_ADMIN。logging 還沒起來，結果先記著，由 log_startup_privilege_drop() 寫出。
   */
  void drop_startup_privileges();

  /// 把 drop_startup_privileges() 的結果寫進 sunshine.log（[VIPLE-CAP]）。
  void log_startup_privilege_drop();
}  // namespace platf
#endif

namespace dyn {
  typedef void (*apiproc)(void);

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict = true);
  void *handle(const std::vector<const char *> &libs);

}  // namespace dyn
