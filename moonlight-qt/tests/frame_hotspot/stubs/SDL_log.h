// 測試用的替身：framehotspot.h 的 log 印到 stdout 並留給測試比對
#pragma once
#include <cstdarg>
#include <cstdio>
#include <string>
enum { SDL_LOG_CATEGORY_APPLICATION = 0 };
inline std::string& testLog()
{
    static std::string s;
    return s;
}
inline void testLogV(const char* fmt, va_list ap)
{
    char buf[2048];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    testLog() += std::string(buf) + "\n";
}
inline void SDL_LogInfo(int, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    testLogV(fmt, ap);
    va_end(ap);
}
inline void SDL_LogWarn(int, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    testLogV(fmt, ap);
    va_end(ap);
}
