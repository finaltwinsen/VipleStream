// 單元測試用的 SDL 替身：只提供 upscale_auto.h 用到的 log 與時間函式，
// 時間由測試控制（g_fakeTicksMs），不必連 SDL。
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>

#define SDL_LOG_CATEGORY_APPLICATION 0

inline bool g_sdlLogQuiet = true;
inline uint64_t g_fakeTicksMs = 100000;

inline void SDL_LogInfo(int, const char* fmt, ...)
{
    if (g_sdlLogQuiet) return;
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}

inline void SDL_LogWarn(int c, const char* fmt, ...)
{
    if (g_sdlLogQuiet) return;
    (void)c;
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}

inline uint64_t SDL_GetTicks64() { return g_fakeTicksMs; }
