// §VR-NOTICE：原生 Android（Quest）S2C NOTICE 的純邏輯單元測試（不連 Android）。
// 測 qxr_vrnotice.h：正常 {code}、帶 reason {code, reason}、過短、未知代碼、重複重送。
// 建置：g++ -std=c++17 -I<moonlight-android jni/viple-openxr> notice_test.cpp -o notice_test（見 build.sh）
#include "qxr_vrnotice.h"

#include "VipleVr.h"

#include <cstdio>

using qxr_vrnotice::Deduper;
using qxr_vrnotice::Fields;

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

int main()
{
    Fields f;

    // ---- 正常：只有 code 的舊格式（reason=0、hasReason=false）----
    const uint8_t padOff[] = {VIPLE_VR_NOTICE_PAD_OFF_MANUAL};
    CHECK(qxr_vrnotice::parse(padOff, 1, &f));
    CHECK(f.code == VIPLE_VR_NOTICE_PAD_OFF_MANUAL);
    CHECK(f.reason == 0);
    CHECK(!f.hasReason);

    // ---- 正常：帶 reason（NOTICE 6 的 DegradeReason 0x80 也要完整保留）----
    const uint8_t degraded[] = {VIPLE_VR_NOTICE_DUAL_GPU_DEGRADED, VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU};
    CHECK(qxr_vrnotice::parse(degraded, 2, &f));
    CHECK(f.code == VIPLE_VR_NOTICE_DUAL_GPU_DEGRADED);
    CHECK(f.reason == VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU);
    CHECK(f.hasReason);

    const uint8_t steamBusy[] = {VIPLE_VR_NOTICE_STEAM_BUSY, 1};
    CHECK(qxr_vrnotice::parse(steamBusy, 2, &f));
    CHECK(f.code == VIPLE_VR_NOTICE_STEAM_BUSY);
    CHECK(f.reason == 1);
    CHECK(f.hasReason);

    // ---- 過短：0 byte、負長度、空 pointer 都不可以讀越界 ----
    f = Fields{};
    f.code = 0x55;
    CHECK(!qxr_vrnotice::parse(padOff, 0, &f));
    CHECK(!qxr_vrnotice::parse(padOff, -1, &f));
    CHECK(!qxr_vrnotice::parse(nullptr, 1, &f));
    CHECK(!qxr_vrnotice::parse(padOff, 1, nullptr));
    CHECK(f.code == 0x55);  // 失敗時不改 out

    // ---- 未知代碼：照樣解析交給 UI 顯示通用文字（不能當成場次結束）----
    const uint8_t unknown[] = {0xFE, 0x7F};
    CHECK(qxr_vrnotice::parse(unknown, 2, &f));
    CHECK(f.code == 0xFE);
    CHECK(f.reason == 0x7F);
    CHECK(f.hasReason);

    // ---- 重複：同一則重送只接受第一次 ----
    Deduper d;
    Fields first{};
    first.code = VIPLE_VR_NOTICE_STEAM_BUSY;
    first.reason = 2;
    first.hasReason = true;
    CHECK(d.accept(first));
    CHECK(!d.accept(first));            // reliable 重傳，一模一樣
    CHECK(!d.accept(first));
    const uint8_t bushedUpdating[] = {VIPLE_VR_NOTICE_STEAM_BUSY, 1};
    CHECK(qxr_vrnotice::parse(bushedUpdating, 2, &f));
    CHECK(d.accept(f));                 // code 相同但 reason 變了：新訊息
    Fields padOn{};
    padOn.code = VIPLE_VR_NOTICE_PAD_ON_MANUAL;
    CHECK(d.accept(padOn));
    CHECK(d.accept(first));             // 中間隔了別的提示，同一則再來仍算新出現
    d.reset();
    CHECK(d.accept(first));             // 新的一場可以再提示
    CHECK(!d.accept(first));

    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
