/**
 * @file src/platform/linux/vr_linux_log.h
 * @brief Linux VR 骨架的 log 切換。
 *
 * 進 Sunshine 建置時走專案的 BOOST_LOG。獨立測試（VIPLE_VR_LINUX_STANDALONE）
 * 沒有 Boost，用一行一個的 cerr 替身，呼叫點仍然寫 BOOST_LOG(info) << "..."。
 */
#pragma once

#if defined(VIPLE_VR_LINUX_STANDALONE)

  // standard includes
  #include <iostream>
  #include <mutex>

namespace platf::linux_vr {
  class LogLine {
  public:
    LogLine():
        lock_(mu()) {
    }

    ~LogLine() {
      std::cerr << '\n';
    }

    LogLine(const LogLine &) = delete;
    LogLine &operator=(const LogLine &) = delete;

    template<class T>
    LogLine &operator<<(const T &value) {
      std::cerr << value;
      return *this;
    }

  private:
    static std::mutex &mu() {
      static std::mutex m;
      return m;
    }

    std::lock_guard<std::mutex> lock_;
  };
}  // namespace platf::linux_vr

  #define BOOST_LOG(sev) ::platf::linux_vr::LogLine()

#else

  // local includes
  #include "src/logging.h"

#endif
