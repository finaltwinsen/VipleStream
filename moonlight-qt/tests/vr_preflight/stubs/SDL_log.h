// 測試用的替身：vrlauncher.cpp 帶進來的 streaming/framehotspot.h 會 #include <SDL_log.h>。
// log 函式由同目錄的 SDL_compat.h 提供（每一行交給 test_check.cpp 的 testLogLine）。

#pragma once

#include "SDL_compat.h"
