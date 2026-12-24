// §D3D11-OCCLUDED 視窗被完全遮住時跳過呈現的狀態判斷單元測試（不依賴 Qt／SDL／D3D）。
// 以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "d3d11va_present.h"

#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using D3D11Present::Occlusion;

int main()
{
    // DXGI_STATUS_OCCLUDED 是成功碼，不能當成失敗；其他成功／失敗碼都不是遮蔽。
    CHECK(D3D11Present::isOccludedHr(0x087A0001L));
    CHECK(!D3D11Present::isOccludedHr(0));
    CHECK(!D3D11Present::isOccludedHr(0x887A0005L));  // DXGI_ERROR_DEVICE_REMOVED

    Occlusion o;
    CHECK(!o.occluded());
    CHECK(!o.hidden(false));
    CHECK(o.hidden(true));  // 最小化本來就該跳過，即使還沒被標成遮蔽
    CHECK(!o.needsProbe(false));
    CHECK(!o.needsProbe(true));

    // 一般 Present 成功：維持正常呈現。
    o.notePresent(0);
    CHECK(!o.occluded());
    CHECK(!o.hidden(false));
    CHECK(!o.needsProbe(false));

    // 裝置移除等失敗碼不當成遮蔽，照舊交給既有的裝置重建路徑。
    o.notePresent(0x887A0005L);
    CHECK(!o.occluded());

    // Present 回遮蔽：下一張開始跳過，且要先問 Present(TEST) 看得到沒。
    o.notePresent(D3D11Present::kStatusOccluded);
    CHECK(o.occluded());
    CHECK(o.hidden(false));
    CHECK(o.hidden(true));
    CHECK(o.needsProbe(false));
    CHECK(!o.needsProbe(true));  // 最小化時不呼叫 TEST

    // 同一張後面的 Present 回一般成功碼也不立刻解除，下一張開頭由 TEST 確認。
    o.notePresent(0);
    CHECK(o.occluded());
    CHECK(o.needsProbe(false));

    // TEST 仍回遮蔽：繼續跳過。
    o.noteProbe(D3D11Present::kStatusOccluded);
    CHECK(o.occluded());
    CHECK(o.hidden(false));
    CHECK(o.needsProbe(false));

    // TEST 回成功：還原，下一張直接恢復繪製。
    o.noteProbe(0);
    CHECK(!o.occluded());
    CHECK(!o.hidden(false));
    CHECK(!o.needsProbe(false));

    // TEST 失敗（例如裝置移除）：不留在遮蔽狀態，讓正常路徑的 Present 去回報失敗並要求重建。
    o.notePresent(D3D11Present::kStatusOccluded);
    o.noteProbe(0x887A0005L);
    CHECK(!o.occluded());
    CHECK(!o.hidden(false));

    // 反覆遮蔽／還原。
    o.notePresent(D3D11Present::kStatusOccluded);
    CHECK(o.hidden(false));
    o.noteProbe(0);
    CHECK(!o.hidden(false));
    o.notePresent(D3D11Present::kStatusOccluded);
    CHECK(o.hidden(false));

    printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
