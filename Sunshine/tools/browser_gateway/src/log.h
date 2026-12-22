/**
 * @file log.h
 * @brief 閘道的 log：寫 stdout，一行一筆 `<level 0-5> <訊息>`，由 server 收進自己的 log。
 *
 * 等級數字與 server 的 min_log_level 相同（0 verbose、1 debug、2 info、3 warning、4 error、5 fatal）。
 * 規矩：網址裡的 token、配對碼、cookie、使用者輸入的文字、應用程式名稱一律不寫進來。
 */
#pragma once

#include <format>
#include <string>
#include <string_view>

namespace gw::log {
  enum level_e : int {
    verbose = 0,
    debug = 1,
    info = 2,
    warning = 3,
    error = 4,
    fatal = 5
  };

  void set_level(int min_level);
  bool enabled(int level);
  /// 訊息裡的換行與控制字元會換成空白：一筆就是一行，外面來的字串不能多造出一筆假的 log。
  void write(int level, std::string_view message);

  template<class... Args>
  void print(int level, std::format_string<Args...> fmt, Args &&...args) {
    if (enabled(level)) {
      write(level, std::format(fmt, std::forward<Args>(args)...));
    }
  }
}  // namespace gw::log
