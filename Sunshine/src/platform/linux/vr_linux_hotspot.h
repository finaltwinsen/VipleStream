/**
 * @file src/platform/linux/vr_linux_hotspot.h
 * @brief §HOTSPOT-LINUX（2026-12-07）：Linux 主機經 NetworkManager（D-Bus）加入頭盔熱點。
 *
 * platf::vr_hotspot_* 的 Linux 實作在 vr_linux_hotspot.cpp（宣告在 platform/common.h）。這裡只放 Linux 專用的兩個入口。
 */
#pragma once

#include <string>

namespace platf::linux_hotspot {
  /// server 啟動時呼叫：上一次（被 kill、當掉）留下的暫時連線設定刪掉。NetworkManager 不在就什麼都不做。
  void startup_recover();

  /// /serverinfo 要不要宣告 HOTSPOT_FLAT：NetworkManager 在、polkit 允許、至少有一張無線網卡。結果快取 30 秒。
  bool available();

  /// §HOTSPOT-BORROW（2026-12-13）：nvhttp 的 /launch、/resume 記下這一場 client 連進來的本機位址與 client 位址
  /// （正規化的字串）。借用已連線的無線網卡之前，用它們找出 client 的路徑走哪張卡——那張絕對不借。
  void note_client(const std::string &local_addr, const std::string &peer_addr);
}  // namespace platf::linux_hotspot
