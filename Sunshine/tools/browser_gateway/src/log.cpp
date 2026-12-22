/**
 * @file log.cpp
 */
#include "log.h"

#include <atomic>
#include <cstdio>
#include <mutex>

namespace gw::log {
  namespace {
    std::atomic<int> min_level_v {info};
    std::mutex out_mutex;
    constexpr size_t max_line = 2000;
  }  // namespace

  void set_level(int min_level) {
    min_level_v.store(min_level < verbose ? verbose : min_level > fatal ? fatal : min_level);
  }

  bool enabled(int level) {
    return level >= min_level_v.load(std::memory_order_relaxed);
  }

  void write(int level, std::string_view message) {
    if (!enabled(level)) {
      return;
    }
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
      message.remove_suffix(1);
    }
    if (message.empty()) {
      return;
    }
    std::string line;
    line.reserve(message.size() + 3);
    line += static_cast<char>('0' + (level < 0 ? 0 : level > 5 ? 5 : level));
    line += ' ';
    for (const char c : message.substr(0, max_line)) {
      line += static_cast<unsigned char>(c) < 0x20 || c == 0x7f ? ' ' : c;
    }
    line += '\n';

    const std::lock_guard lock {out_mutex};
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
  }
}  // namespace gw::log
