/**
 * @file src/platform/windows/browser_firewall.h
 * @brief §BROWSER：替瀏覽器串流的閘道補上防火牆規則。
 */
#pragma once

#include <filesystem>
#include <string>

namespace browser_stream {
  /**
   * @brief server 自己已有放行規則、閘道卻沒有時，逐條照 server 的規則替閘道補上（TCP 與 UDP 分開看）。
   *
   * 設定檔（網域／私人／公用）、位址與介面的限制都照抄，封鎖規則也抄：使用者把 server 限制在私人網路時，
   * 閘道不可以因此在公用網路上開放。閘道已經有規則（就算停用）時不動它。
   *
   * 安裝檔會加這兩條規則，但從舊版自動更新（或解壓 zip）上來的人不會跑到那一段：更新時執行的是舊版程式裡的腳本。
   * 少了規則時區網裡的瀏覽器只會連線逾時，看不出原因。
   *
   * 使用者自己沒有替 server 開放（例如用別家防火牆、或刻意擋掉）時什麼都不做。
   * @return 要寫進 log 的一句話；空字串＝規則本來就在，沒有做任何事。
   */
  std::string ensure_firewall_rules(const std::filesystem::path &gateway);
}  // namespace browser_stream
