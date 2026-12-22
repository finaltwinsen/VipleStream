// §VR-RFI-EARLY 離線測試（moonlight-common-c StreamGuards.h）：恢復點比 REFRESH_START 早到時要當場算恢復
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "StreamGuards.h"

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok: %s\n", msg); else { printf("FAIL: %s\n", msg); fails++; } } while (0)

int main(void)
{
    CHECK(!sgVrRefreshAlreadyDone(false, 0, 0), "nothing received yet");
    CHECK(sgVrRefreshAlreadyDone(true, 110, 110), "single-frame wave already received");
    CHECK(sgVrRefreshAlreadyDone(true, 112, 110), "a later recovery point also covers it");
    CHECK(!sgVrRefreshAlreadyDone(true, 105, 110), "recovery point of an older wave does not count");
    CHECK(!sgVrRefreshAlreadyDone(true, 109, 113), "multi-frame wave is not finished");
    CHECK(sgVrRefreshAlreadyDone(true, 2, 0xFFFFFFFEu), "frame number wraps");
    CHECK(!sgVrRefreshAlreadyDone(true, 0xFFFFFFFEu, 2), "frame number wraps (older)");
    return fails ? 1 : 0;
}
