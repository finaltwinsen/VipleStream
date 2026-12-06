// 測試用的替身：產品的 app/streaming/session.h 會帶進整個串流管線（SDL、FFmpeg、moonlight-common-c）。
// vrlauncher.cpp 只用到 §FRAME-HOTSPOT-EARLY 讀熱點帳密的那一個靜態函式；測試裡一律回「沒有」，
// App 啟動時就不會去開熱點。宣告要和產品的 Session::readVrHotspotCreds 一樣。
// 建置時 stubs 目錄排在 include 路徑的最前面（見 run_tests.ps1），#include "streaming/session.h" 會拿到這一份。

#pragma once

#include <string>

class Session
{
public:
    static bool readVrHotspotCreds(std::string*, std::string*) { return false; }
};
