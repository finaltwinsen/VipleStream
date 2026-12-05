// 測試用的替身：relaytls.cpp 只用到 SDL_LogInfo／SDL_LogWarn。印到 stderr，並把每一行留在
// g_relayTlsTestLog 給測試檢查。
#pragma once

#include <cstdarg>
#include <cstdio>
#include <string>

#define SDL_LOG_CATEGORY_APPLICATION 0

inline std::string &relayTlsTestLog() {
    static std::string log;
    return log;
}

inline void relayTlsTestLogV(const char *level, const char *fmt, va_list ap) {
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    std::fprintf(stderr, "    %s %s\n", level, buf);
    relayTlsTestLog() += level;
    relayTlsTestLog() += ' ';
    relayTlsTestLog() += buf;
    relayTlsTestLog() += '\n';
}

inline void SDL_LogInfo(int, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    relayTlsTestLogV("I", fmt, ap);
    va_end(ap);
}

inline void SDL_LogWarn(int, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    relayTlsTestLogV("W", fmt, ap);
    va_end(ap);
}
