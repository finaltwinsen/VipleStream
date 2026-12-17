// 測試用的最小替身：只把訊息印到 stderr
#pragma once
#include <cstdarg>
#include <cstdio>

#define SDL_LOG_CATEGORY_APPLICATION 0

static inline void testLog(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}
#define SDL_LogInfo(cat, ...) testLog(__VA_ARGS__)
#define SDL_LogWarn(cat, ...) testLog(__VA_ARGS__)
#define SDL_LogError(cat, ...) testLog(__VA_ARGS__)
