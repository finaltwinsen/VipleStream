// 測試用的假 SDL：時鐘由測試控制、log 收進 g_Logs
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
extern uint64_t g_FakeMs;
extern std::vector<std::string> g_Logs;
#define SDL_LOG_CATEGORY_APPLICATION 0
inline uint64_t SDL_GetTicks64() { return g_FakeMs; }
inline uint64_t SDL_GetPerformanceCounter() { return g_FakeMs * 1000ull; }
inline uint64_t SDL_GetPerformanceFrequency() { return 1000000ull; }
inline void sdl_fake_log(const char* fmt, va_list ap)
{
    char b[1024];
    vsnprintf(b, sizeof(b), fmt, ap);
    g_Logs.emplace_back(b);
    std::printf("    log: %.150s\n", b);
}
inline void SDL_LogInfo(int, const char* fmt, ...) { va_list ap; va_start(ap, fmt); sdl_fake_log(fmt, ap); va_end(ap); }
inline void SDL_LogWarn(int, const char* fmt, ...) { va_list ap; va_start(ap, fmt); sdl_fake_log(fmt, ap); va_end(ap); }
