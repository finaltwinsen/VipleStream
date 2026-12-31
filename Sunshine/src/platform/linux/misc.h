/**
 * @file src/platform/linux/misc.h
 * @brief Miscellaneous declarations for Linux.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <optional>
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

namespace platf {
  /**
   * @brief §CLIENT-CURSOR（Linux／KMS）：kmsgrab 的 update_cursor() 每抓一張畫面就發布的最新快照，
   *        platf::client_cursor_sample() 在取樣執行緒讀它（行程層級、mutex 保護）。
   * @details 座標全部是像素。plane_x／plane_y 是游標平面目前的 CRTC_X／CRTC_Y（點陣左上角）；
   *          照 kmsgrab blend_cursor 的既有算法，平面在它所屬螢幕內的位移是「plane － img_offset」
   *          （img_offset 是這台螢幕在 framebuffer 裡的 crtc->x／y），桌面的位置再加 screen_offset
   *          （這台螢幕在桌面裡的位移，display 的 offset_x／offset_y）。
   *          env_width／env_height 是整個桌面的物理尺寸，env_logical_*／logical_* 是邏輯（縮放後）尺寸；
   *          縮放時物理與邏輯差一截（scalar_tpcoords），取樣端在那種情況下回 unknown，不在這裡換算。
   *          pixels 只在游標 serial 變化時才跟著換新的一份（shared_ptr，讀端不用複製整張）；
   *          at_ms 是發布時刻，太久沒更新代表擷取停了，讀端視為 unknown。
   */
  struct kms_cursor_snapshot_t {
    bool has = false;         ///< 發布過至少一次
    bool fb_present = false;  ///< 游標平面目前有 FB 且點陣已下載（visible）；沒有 FB 一律 unknown，不可回 hidden
    int plane_x = 0;
    int plane_y = 0;
    int screen_offset_x = 0;  ///< 這台在擷取的螢幕在桌面裡的位移（display offset_x）
    int screen_offset_y = 0;
    int img_offset_x = 0;  ///< 這台 CRTC 在 framebuffer 裡的位移（crtc->x）
    int img_offset_y = 0;
    int display_width = 0;   ///< 這台螢幕的寬／高（viewport）
    int display_height = 0;
    int env_width = 0;       ///< 整個桌面物理寬／高，0＝不知道
    int env_height = 0;
    int env_logical_width = 0;   ///< 整個桌面邏輯寬／高（未設縮放時是 0）
    int env_logical_height = 0;
    int logical_width = 0;   ///< 這台螢幕邏輯寬／高（未設縮放時是 0）
    int logical_height = 0;
    bool rotated = false;       ///< 面板旋轉過（90／180／270）：座標方向不同，讀端回 unknown
    std::uint32_t src_w = 0;    ///< 未裁點陣尺寸（SRC 取得的來源矩形）
    std::uint32_t src_h = 0;
    std::uint32_t dst_w = 0;  ///< 平面顯示尺寸（CRTC_W／H）；與 src 不同代表被縮放，讀端回 unknown
    std::uint32_t dst_h = 0;
    unsigned long serial = 0;  ///< 點陣下載次數（serial 變了 pixels 才換）
    std::shared_ptr<const std::vector<std::uint8_t>> pixels;  ///< 預乘 ARGB8888 位元組，src_w×src_h×4
    std::uint64_t at_ms = 0;  ///< 發布時刻（steady_clock 毫秒，與 cursor_visibility::clock_ms 同一顆）
  };

  /// §CLIENT-CURSOR（Linux／KMS）：擷取執行緒發布最新快照（見 kms_cursor_snapshot_t）。
  void publish_kms_cursor_snapshot(kms_cursor_snapshot_t snapshot);

  /// §CLIENT-CURSOR（Linux／KMS）：取樣執行緒讀最新快照；從沒發布過回空。
  std::optional<kms_cursor_snapshot_t> read_kms_cursor_snapshot();

  /**
   * @brief §CLIENT-CURSOR（Linux／KWin 虛擬螢幕）：metadata 串流（B）發布的最新游標快照，
   *        platf::client_cursor_sample() 在取樣執行緒讀它（行程層級、mutex 保護，寫入在 PipeWire 回呼）。
   * @details 比照 kms_cursor_snapshot_t，但 KWin 的 SPA_META_Cursor 本來就帶熱點，不用量測。
   *          pos_x／pos_y 是熱點在這個輸出裡的像素位置（meta 的 position），hot_x／hot_y 是圖內熱點（meta 的 hotspot）；
   *          screen_offset 是這台輸出在桌面裡的位移（display 的 offset_x／offset_y），
   *          display_width／display_height 是輸出像素大小，env_width／env_height 是 display 的桌面外框，
   *          1080p@1x 時兩者一致（見 misc.cpp 座標換算的說明）。
   *          pixels 是預乘 RGBA 的原始圖（打包成行）；只在圖真的變了（bitmap_offset≠0）那一個 buffer 才換一份新的，
   *          位置的 buffer 沿用同一份 shared_ptr，所以讀端比指標就知道圖變沒變。
   *          alive＝B 還活著：游標不動就沒有新 buffer，不能拿 at_ms 判過期，讀端用 alive 判。
   *          sole_output＝這台是接到自己以外的輸出全關時（id==0 才回 hidden，否則游標可能在別台輸出，讀端回 unknown）。
   */
  struct kwin_cursor_snapshot_t {
    bool has = false;         ///< 至少看過一個帶游標 meta 的 buffer
    bool alive = false;       ///< B 串流還活著（capture 結束或 B 斷掉就清掉、has 也清）
    bool visible = false;     ///< 最後一個 meta 的 id≠0；id==0＝藏起來或不在這個輸出
    bool sole_output = false;
    int pos_x = 0;
    int pos_y = 0;
    int hot_x = 0;
    int hot_y = 0;
    std::uint32_t src_w = 0;  ///< 圖的原始尺寸（未裁的預乘 RGBA）
    std::uint32_t src_h = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> pixels;  ///< 預乘 RGBA，src_w×src_h×4（行已打包）
    int screen_offset_x = 0;
    int screen_offset_y = 0;
    int display_width = 0;
    int display_height = 0;
    int env_width = 0;
    int env_height = 0;
    std::uint64_t at_ms = 0;  ///< 發布時刻（steady_clock 毫秒，與 cursor_visibility::clock_ms 同一顆）；只供除錯，不判過期
  };

  /// §CLIENT-CURSOR（Linux／KWin）：B 的 PipeWire 回呼發布最新快照（見 kwin_cursor_snapshot_t）。
  void publish_kwin_cursor_snapshot(kwin_cursor_snapshot_t snapshot);

  /// §CLIENT-CURSOR（Linux／KWin）：取樣執行緒讀最新快照；從沒發布過回空（alive＝false 的空快照代表 B 已收或斷掉）。
  std::optional<kwin_cursor_snapshot_t> read_kwin_cursor_snapshot();
}  // namespace platf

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
