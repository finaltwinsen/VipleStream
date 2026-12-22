/**
 * @file check.h
 * @brief 測試共用：失敗印出位置並讓行程回傳非 0。
 */
#pragma once

#include <cstdio>

inline int g_failed = 0;
inline int g_checks = 0;

#define CHECK(expr) \
  do { \
    ++g_checks; \
    if (!(expr)) { \
      ++g_failed; \
      std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); \
    } \
  } while (0)

inline int report(const char *name) {
  std::printf("%s: %d checks, %d failed\n", name, g_checks, g_failed);
  return g_failed ? 1 : 0;
}
