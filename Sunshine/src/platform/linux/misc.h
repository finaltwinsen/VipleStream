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
  /// 清掉 ambient capabilities。permitted 留著，KMS／優先權仍可在行程內暫時拉起 effective。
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
   * @brief main() 開頭呼叫：先建立 DRM 執行緒（保留 CAP_SYS_ADMIN），再讓主執行緒丟掉 CAP_SYS_ADMIN（保留 CAP_SYS_NICE）。
   *
   * 之後由主執行緒建立的執行緒都不帶 CAP_SYS_ADMIN。logging 還沒起來，結果先記著，由 log_startup_privilege_drop() 寫出。
   * 依上游 Sunshine c553565b。
   */
  void drop_startup_privileges();

  /// 把 drop_startup_privileges() 的結果寫進 sunshine.log（[VIPLE-CAP]）。
  void log_startup_privilege_drop();

  /// 以 [VIPLE-CAP] 記下「呼叫這條執行緒」的 capability（讀 /proc/thread-self/status）。
  void log_thread_cap_sets(const char *where);

  #ifdef SUNSHINE_BUILD_DRM
  namespace kms {
    /**
     * @brief 建立專門處理 DRM 的執行緒，它保留 CAP_SYS_ADMIN（permitted；只在每個工作期間拉 effective）。
     *
     * 必須在主執行緒丟掉 CAP_SYS_ADMIN 之前呼叫，因為新執行緒繼承建立者當時的 capability。依上游 Sunshine c553565b。
     */
    void ensure_privileged_drm_worker_started();

    /**
     * @brief 讓 DRM 執行緒丟掉 CAP_SYS_ADMIN 與 CAP_SYS_NICE。不可逆；之後的 DRM 工作改以一般權限執行。
     *
     * @param why 寫進 log 的原因。
     */
    void drop_drm_worker_privileges(const char *why);

    /// 以 [VIPLE-CAP] 記下 DRM 執行緒目前的 capability（在 DRM 執行緒上讀 /proc/thread-self/status）。
    void log_drm_worker_caps(const char *where);

    /**
     * @brief 在 DRM 執行緒上開啟 DRM card 節點（open(path, O_RDWR | O_CLOEXEC)）。
     *
     * @return 檔案描述元；失敗或 DRM 執行緒已停止時回 -1。
     */
    int privileged_open_drm_card_fd(const char *path);
  }  // namespace kms
  #endif
}  // namespace platf
#endif

namespace dyn {
  typedef void (*apiproc)(void);

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict = true);
  void *handle(const std::vector<const char *> &libs);

}  // namespace dyn
