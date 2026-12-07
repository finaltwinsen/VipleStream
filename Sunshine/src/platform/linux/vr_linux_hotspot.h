/**
 * @file src/platform/linux/vr_linux_hotspot.h
 * @brief §HOTSPOT-LINUX（2026-12-07）：Linux 主機經 NetworkManager（D-Bus）加入頭盔熱點。
 *
 * platf::vr_hotspot_* 的 Linux 實作在 vr_linux_hotspot.cpp（宣告在 platform/common.h）。這裡只放 Linux 專用的兩個入口。
 */
#pragma once

namespace platf::linux_hotspot {
  /// server 啟動時呼叫：上一次（被 kill、當掉）留下的暫時連線設定刪掉。NetworkManager 不在就什麼都不做。
  void startup_recover();

  /// /serverinfo 要不要宣告 HOTSPOT_FLAT：NetworkManager 在、polkit 允許、至少有一張無線網卡。結果快取 30 秒。
  bool available();
}  // namespace platf::linux_hotspot
