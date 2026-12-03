/**
 * @file src/platform/linux/display_wake.h
 * @brief §VIPLE-WAKE：擷取找不到螢幕時，先把休眠中的螢幕叫醒再重試。
 */
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace platf::display_wake {

  /**
   * @brief 叫醒螢幕，直到 ready() 回傳 true 或時間用完。
   * @details 一開始先問一次 ready()，已經可以用就不送任何喚醒。
   *          喚醒順序：暫時的 uinput 滑鼠來回移動 1 px（不綁桌面，KDE／GNOME／wlroots／X11 都會把
   *          輸入當成使用者活動）→ 約 1.5 秒還沒好才補 D-Bus（org.freedesktop.ScreenSaver、GNOME 的
   *          Mutter PowerSaveMode）與 KDE 的 `kscreen-doctor --dpms on`。
   *          ready() 只在 sysfs 顯示有接頭已啟用時才再呼叫（它通常是整套 KMS 列舉，不便宜）。
   *          叫不醒會進入冷卻（15 秒內不再送喚醒，只問 ready()），避免編碼器探測每顆都等一次。
   *          不會讓螢幕一直亮著：喚醒只是一次使用者活動，之後的休眠仍由桌面的電源管理決定。
   * @param why 呼叫原因（只寫進 log）。
   * @param ready 判斷擷取是否已經可用；在內部的 mutex 底下呼叫，彼此不會並行。
   * @return ready() 最後是否為 true。
   */
  bool wake_and_wait(std::string_view why, const std::function<bool()> &ready);

  /**
   * @brief 目前 /sys/class/drm 底下各接頭的狀態摘要（例如 `card0-DP-2=disconnected/disabled`）。
   */
  std::string connector_summary();

}  // namespace platf::display_wake
