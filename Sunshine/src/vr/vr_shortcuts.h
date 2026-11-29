/**
 * @file src/vr/vr_shortcuts.h
 * @brief §VR-SHORTCUT：把不在 steamapps.vrmanifest 裡的 Steam 遊戲當成 VR 遊戲，並帶自訂啟動參數。
 *
 * 設定 `vr_shortcuts`（預設空）是以 `;` 分隔的項目，每項 `<appid>[,<token>[,<token>...]] [<args>]`。
 * token 是 `auto`（預設，照既有 §VR-PADMODE）｜`vr`（一律 VR 手把）｜`xbox`（一律手把模式）｜
 * `touch`（VR 手把，但這一場以 Oculus Touch 型別出現：UEVR 這類程式只帶 Rift／Vive／Touch／Index 的預設綁定，
 * 認不得 Steam Frame 手把，按鍵完全進不去——2026-11-28 Palworld＋UEVR 實測）｜
 * `direct`（§PALVR-DIRECT：這一場用 captureSource=2，不改手把）。手把 token 最多一個，`direct` 最多一個，順序不拘。
 * 例：`593600,vr -pixarkvr`、`593600 -pixarkvr; 12345,xbox`、`1623730,xbox,direct -emulatestereo`。
 *
 * 純函式、不讀設定檔。語法警告只該在套用設定時印一次；清單重掃與手把輪詢要傳空的 warn，
 * 否則每 500 ms 會把同一行再印一次。
 */
#pragma once

#include <cstddef>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>


namespace vr::shortcuts {

  /// `auto` 是關鍵字，所以列舉叫 automatic；寫進 log／ctx 時仍是 "auto"
  enum class pad_e {
    automatic,
    vr,
    xbox,
    touch,  ///< VR 手把，但以 Oculus Touch 型別出現（2026-11-28）
  };

  struct entry_t {
    std::string app_id;
    pad_e pad = pad_e::automatic;
    std::string args;
    bool direct = false;  ///< §PALVR-DIRECT：這一場走直接提交。不影響 pad
  };

  /// 1～10 位數字。不去掉前導 0（`0593600` 與 `593600` 是不同的 id）
  inline bool app_id_ok(std::string_view id) {
    if (id.empty() || id.size() > 10) {
      return false;
    }
    for (const char c : id) {
      if (c < '0' || c > '9') {
        return false;
      }
    }
    return true;
  }

  /// 參數字元集 `[A-Za-z0-9 _.,:=+/\-]`，長度 ≤ 200。空字串合法（只把遊戲標成 VR）
  inline bool args_ok(std::string_view args) {
    if (args.size() > 200) {
      return false;
    }
    for (const unsigned char c : args) {
      const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' || c == '.' || c == ',' || c == ':' || c == '=' || c == '+' || c == '/' || c == '-';
      if (!ok) {
        return false;
      }
    }
    return true;
  }

  inline const char *pad_name(pad_e pad) {
    switch (pad) {
      case pad_e::vr:
        return "vr";
      case pad_e::xbox:
        return "xbox";
      case pad_e::touch:
        return "touch";
      case pad_e::automatic:
        return "auto";
    }
    return "auto";
  }

  /// warn 收到的是整行 log（含 tag）。空的 warn＝安靜略過。callback 不可把 string_view 留到呼叫結束之後
  inline std::vector<entry_t> parse_warned(std::string_view text, const std::function<void(std::string_view)> &warn) {
    const auto warn_entry = [&](std::string_view raw, std::string_view reason) {
      if (!warn) {
        return;
      }
      std::string snip;
      const std::size_t n = raw.size() < 40 ? raw.size() : 40;
      snip.reserve(n);
      for (std::size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        // 控制字元換成 '?'，警告才維持一行
        snip.push_back(c < 0x20 || c == 0x7f ? '?' : static_cast<char>(c));
      }
      warn(std::format("[VIPLE-VR-SHORTCUT] ignored entry \"{}\": {}", snip, reason));
    };

    const auto is_ws = [](char c) {
      return c == ' ' || c == '\t';
    };
    const auto trim = [&](std::string_view s) {
      while (!s.empty() && is_ws(s.front())) {
        s.remove_prefix(1);
      }
      while (!s.empty() && is_ws(s.back())) {
        s.remove_suffix(1);
      }
      return s;
    };

    std::vector<entry_t> out;
    std::size_t begin = 0;
    while (begin < text.size()) {
      const auto semi = text.find(';', begin);
      const auto raw = text.substr(begin, semi == std::string_view::npos ? std::string_view::npos : semi - begin);
      begin = semi == std::string_view::npos ? text.size() : semi + 1;

      const auto body = trim(raw);
      if (body.empty()) {
        continue;  // 多餘的分號、空白項：不警告
      }

      std::size_t i = 0;
      while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        ++i;
      }
      // 超過 10 位不算「10 位 id 加上參數」，整項是不合法的 app id
      if (i == 0 || i > 10) {
        warn_entry(raw, "invalid app id");
        continue;
      }
      const std::string app_id {body.substr(0, i)};
      auto rest = body.substr(i);
      while (!rest.empty() && is_ws(rest.front())) {
        rest.remove_prefix(1);
      }

      auto pad = pad_e::automatic;
      bool direct = false;
      bool saw_pad = false;
      std::string args;
      if (!rest.empty() && rest.front() == ',') {
        rest.remove_prefix(1);
        while (!rest.empty() && is_ws(rest.front())) {
          rest.remove_prefix(1);
        }
        bool bad_pad = rest.empty();
        while (!bad_pad && !rest.empty() && !is_ws(rest.front())) {
          std::size_t j = 0;
          while (j < rest.size() && rest[j] != ',' && !is_ws(rest[j])) {
            ++j;
          }
          const auto token = rest.substr(0, j);
          rest.remove_prefix(j);
          if (token.empty()) {
            bad_pad = true;
          } else if (token == "direct") {
            if (direct) {
              bad_pad = true;
            }
            direct = true;
          } else if (token == "auto" || token == "vr" || token == "xbox" || token == "touch") {
            if (saw_pad) {
              bad_pad = true;
            }
            saw_pad = true;
            if (token == "vr") {
              pad = pad_e::vr;
            } else if (token == "xbox") {
              pad = pad_e::xbox;
            } else if (token == "touch") {
              pad = pad_e::touch;
            } else {
              pad = pad_e::automatic;
            }
          } else {
            bad_pad = true;
          }
          if (!bad_pad && !rest.empty() && rest.front() == ',') {
            rest.remove_prefix(1);
            while (!rest.empty() && is_ws(rest.front())) {
              rest.remove_prefix(1);
            }
            if (rest.empty() || is_ws(rest.front())) {
              bad_pad = true;  // 結尾逗號：`593600,xbox,`
            }
          }
        }
        if (bad_pad || (!rest.empty() && !is_ws(rest.front()))) {
          warn_entry(raw, "invalid pad");
          continue;
        }
        while (!rest.empty() && is_ws(rest.front())) {
          rest.remove_prefix(1);
        }
        args.assign(rest);
      } else if (!rest.empty()) {
        // `593600foo` 不是參數：app id 後面只能是結尾、空白或逗號
        if (body[i] != ' ' && body[i] != '\t') {
          warn_entry(raw, "invalid app id");
          continue;
        }
        args.assign(rest);
      }

      if (args.size() > 200) {
        warn_entry(raw, "args longer than 200");
        continue;
      }
      if (!args_ok(args)) {
        warn_entry(raw, "invalid characters in args");
        continue;
      }

      bool dup = false;
      for (const auto &e : out) {
        if (e.app_id == app_id) {
          dup = true;
          break;
        }
      }
      if (dup) {
        continue;  // 同一個 app id 取第一個，不警告
      }
      entry_t entry;
      entry.app_id = app_id;
      entry.pad = pad;
      entry.args = std::move(args);
      entry.direct = direct;
      out.push_back(std::move(entry));
    }
    return out;
  }

  /**
   * @brief 這個 app id 的手把覆寫。true＝xbox、false＝VR 手把、nullopt＝auto、不在清單、或 id 是空的。
   *        不印警告（手把輪詢會一直呼叫）。
   */
  inline std::optional<bool> pad_for(std::string_view text, std::string_view app_id) {
    if (app_id.empty()) {
      return std::nullopt;
    }
    for (const auto &e : parse_warned(text, {})) {
      if (e.app_id == app_id) {
        if (e.pad == pad_e::vr || e.pad == pad_e::touch) {
          return false;
        }
        if (e.pad == pad_e::xbox) {
          return true;
        }
        return std::nullopt;
      }
    }
    return std::nullopt;
  }

  /// §PALVR-DIRECT：這個 app id 的捷徑有沒有 `direct`。空 id、不在清單、語法被略過，都回 false。不印警告。
  inline bool direct_for(std::string_view text, std::string_view app_id) {
    if (app_id.empty()) {
      return false;
    }
    for (const auto &e : parse_warned(text, {})) {
      if (e.app_id == app_id) {
        return e.direct;
      }
    }
    return false;
  }

  // §VR-LAUNCH-HOOK（2026-11-28）：設定 `vr_launch_hooks`（預設空）。VR 啟動某款 Steam 遊戲之後，隔幾秒以主控台使用者執行一個指令。
  // 用途：平面遊戲靠第三方注入器（例：UEVR）才會變成 VR——server 只照 `vr_shortcuts` 把遊戲開起來的話，頭盔看到的是平面遊戲
  //（使用者 11-28 實際遇到：從頭盔點 Palworld，UEVR 沒有人去注入）。
  // 格式：以 `;;` 分隔，每項 `<appid>|<時機>|<指令列>`。指令列原樣交給 CreateProcess（可帶引號），
  // 寫這個設定的人就是主機擁有者，信任層級與 apps.json 的 cmd 相同。
  // 時機有兩種寫法：
  //   `exe:<執行檔名>[+<秒>]`  那個程序一出現就執行（+秒＝出現後再等幾秒，0–600，預設 0）。建議用這個：
  //                            例 `1623730|exe:Palworld-Win64-Shipping.exe+8|schtasks /run /tn MyUevrInject`
  //   `<秒數 0–600>`           啟動指令送出後固定等幾秒。只適合沒有固定程序名稱的情況——使用者 11-28：
  //                            「用時間來判斷不太行，如果使用者一直在選單，這樣的判斷無意義」，注入要嘛看得到進出遊戲、
  //                            要嘛一開始就做；我們分不出遊戲裡的選單與世界，所以做成一開始就注入。
  struct hook_t {
    std::string app_id;
    int delay_s = 0;
    std::string wait_exe;  ///< 非空＝等這個程序出現（delay_s 從出現那一刻起算）
    std::string command;
  };

  template<class Warn>
  inline std::vector<hook_t> parse_hooks(std::string_view text, Warn &&warn) {
    std::vector<hook_t> out;
    const auto trim = [](std::string_view v) {
      while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) {
        v.remove_prefix(1);
      }
      while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r' || v.back() == '\n')) {
        v.remove_suffix(1);
      }
      return v;
    };
    const auto digits = [](std::string_view v, std::size_t max_len) {
      if (v.empty() || v.size() > max_len) {
        return false;
      }
      for (const char c : v) {
        if (c < '0' || c > '9') {
          return false;
        }
      }
      return true;
    };
    std::size_t pos = 0;
    while (pos <= text.size()) {
      const auto end = text.find(";;", pos);
      const auto raw = trim(text.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos));
      pos = end == std::string_view::npos ? text.size() + 1 : end + 2;
      if (raw.empty()) {
        continue;
      }
      const auto p1 = raw.find('|');
      const auto p2 = p1 == std::string_view::npos ? std::string_view::npos : raw.find('|', p1 + 1);
      if (p2 == std::string_view::npos) {
        warn(std::string {"vr_launch_hooks: entry needs <appid>|<delay>|<command>: "} + std::string {raw.substr(0, 60)});
        continue;
      }
      const auto id = trim(raw.substr(0, p1));
      const auto delay = trim(raw.substr(p1 + 1, p2 - p1 - 1));
      const auto cmd = trim(raw.substr(p2 + 1));
      // 時機：`exe:<名稱>[+秒]` 或純秒數
      std::string_view when = delay;
      std::string wait_exe;
      if (when.size() > 4 && when.substr(0, 4) == "exe:") {
        when.remove_prefix(4);
        const auto plus = when.rfind('+');
        std::string_view name = plus == std::string_view::npos ? when : when.substr(0, plus);
        when = plus == std::string_view::npos ? std::string_view {"0"} : when.substr(plus + 1);
        bool name_ok = !name.empty() && name.size() <= 100;
        for (const char c : name) {
          // 只收檔名：英數、空白、`.`、`-`、`_`，不可以有路徑分隔或萬用字元
          const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '-' || c == '_' || c == ' ';
          name_ok = name_ok && ok;
        }
        if (!name_ok) {
          warn(std::string {"vr_launch_hooks: invalid exe name: "} + std::string {raw.substr(0, 60)});
          continue;
        }
        wait_exe.assign(name);
      }
      if (!digits(id, 10) || !digits(when, 3) || cmd.empty() || cmd.size() > 1000) {
        warn(std::string {"vr_launch_hooks: invalid app id, timing or command: "} + std::string {raw.substr(0, 60)});
        continue;
      }
      int d = 0;
      for (const char c : when) {
        d = d * 10 + (c - '0');
      }
      if (d > 600) {
        warn(std::string {"vr_launch_hooks: delay over 600 s: "} + std::string {raw.substr(0, 60)});
        continue;
      }
      out.push_back(hook_t {std::string {id}, d, std::move(wait_exe), std::string {cmd}});
    }
    return out;
  }

}  // namespace vr::shortcuts
