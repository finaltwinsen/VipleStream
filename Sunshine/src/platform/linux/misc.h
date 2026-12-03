/**
 * @file src/platform/linux/misc.h
 * @brief Miscellaneous declarations for Linux.
 */
#pragma once

// standard includes
#include <unistd.h>
#include <vector>

// local includes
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

#ifdef __linux__
namespace platf {
  /// 清掉 ambient capabilities。permitted 留著，KMS／優先權仍可在行程內暫時拉起 effective。
  void clear_ambient_caps();

  /// 只給 exec 自己之前用。ambient 清掉之後，沒有 file capability 的 exec 會丟掉 permitted。
  void raise_ambient_for_reexec();
}  // namespace platf
#endif

namespace dyn {
  typedef void (*apiproc)(void);

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict = true);
  void *handle(const std::vector<const char *> &libs);

}  // namespace dyn
