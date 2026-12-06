// §VR-LAUNCHER：串流子行程結束訊息的純邏輯單元測試（不連 Qt）。
// 測 backend/vrchildend.h：結束狀態怎麼分類、每一種子行程挑哪一句原文。
// 重點：2D 串流（XR 虛擬螢幕）的每一句都不可以出現「VR」；VR 串流的句子維持原樣（翻譯檔的原文不變）。
// 建置：g++ -std=c++17 -I../../app child_end_test.cpp -o child_end_test（見 build.sh）
#include "backend/vrchildend.h"

#include <cstdio>
#include <cstring>
#include <string>

using vrchildend::classify;
using vrchildend::End;
using vrchildend::Kind;
using vrchildend::sourceText;

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        ++g_Checks;                                                    \
        if (!(cond)) {                                                 \
            g_Fail++;                                                  \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
        }                                                              \
    } while (0)

static bool same(const char* a, const char* b)
{
    return a != nullptr && std::strcmp(a, b) == 0;
}

int main()
{
    // ---- 分類 ----
    CHECK(classify(false, 0, false) == End::Ok);
    CHECK(classify(false, 0, true) == End::Ok);            // 正常結束時 stderr 殘留的錯誤行不算失敗
    CHECK(classify(true, 0, false) == End::Crashed);
    CHECK(classify(true, 2, true) == End::Crashed);        // 當掉優先於結束碼與子行程訊息
    CHECK(classify(false, 2, false) == End::AppRunning);
    CHECK(classify(false, 2, true) == End::AppRunning);    // 結束碼 2 有固定的說明，不用子行程那一句（給命令列看的）
    CHECK(classify(false, 1, true) == End::ChildMessage);
    CHECK(classify(false, 1, false) == End::ErrorCode);
    CHECK(classify(false, -1, false) == End::ErrorCode);
    CHECK(classify(false, 3, true) == End::ChildMessage);

    // ---- 沒有固定句子的結果 ----
    for (Kind k : {Kind::VrStream, Kind::DesktopStream}) {
        CHECK(sourceText(k, End::Ok) == nullptr);
        CHECK(sourceText(k, End::ChildMessage) == nullptr);
    }

    // ---- VR 串流：原文跟改之前一字不差（翻譯檔靠原文對應） ----
    CHECK(same(sourceText(Kind::VrStream, End::StartFailed), "Could not start the VR stream."));
    CHECK(same(sourceText(Kind::VrStream, End::Crashed), "The VR stream stopped unexpectedly."));
    CHECK(same(sourceText(Kind::VrStream, End::AppRunning),
               "Another app is running on the host. Quit it first, then start the VR app again."));
    CHECK(same(sourceText(Kind::VrStream, End::ErrorCode), "The VR stream ended with an error (code %1)."));

    // ---- 2D 串流：每一句都有、都不提 VR、跟 VR 的那一句不同 ----
    for (End e : {End::StartFailed, End::Crashed, End::AppRunning, End::ErrorCode}) {
        const char* desktop = sourceText(Kind::DesktopStream, e);
        const char* vr = sourceText(Kind::VrStream, e);
        CHECK(desktop != nullptr && vr != nullptr);
        if (desktop == nullptr || vr == nullptr) {
            continue;
        }
        CHECK(std::strstr(desktop, "VR") == nullptr);
        CHECK(std::strstr(vr, "VR") != nullptr);
        CHECK(std::strcmp(desktop, vr) != 0);
        // 佔位符：只有 ErrorCode 帶 %1（VrLauncher 只在這一種呼叫 arg()）
        const bool hasArg = std::strstr(desktop, "%1") != nullptr;
        CHECK(hasArg == (e == End::ErrorCode));
        CHECK((std::strstr(vr, "%1") != nullptr) == (e == End::ErrorCode));
    }

    // ---- 整條路：2D 串流各種結束方式都不會得到 VR 的句子 ----
    struct Case {
        bool crashed;
        int exitCode;
        bool hasMsg;
    };
    for (const Case& c : {Case{true, 0, false}, Case{true, 1, true}, Case{false, 1, false}, Case{false, 2, false},
                          Case{false, 2, true}, Case{false, 255, false}}) {
        const char* text = sourceText(Kind::DesktopStream, classify(c.crashed, c.exitCode, c.hasMsg));
        CHECK(text != nullptr);
        if (text != nullptr) {
            CHECK(std::string(text).find("VR") == std::string::npos);
        }
    }

    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
