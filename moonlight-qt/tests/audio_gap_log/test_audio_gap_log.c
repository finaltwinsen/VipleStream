// §AUDIO-GAP（moonlight-common-c 的 src/AudioGapLog.h）的單元測試（純邏輯，不需要 Qt／SDL／網路）。
//   bash moonlight-qt/tests/audio_gap_log/build.sh
#include "../../moonlight-common-c/moonlight-common-c/src/AudioGapLog.h"

#include <stdio.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void feed(AUDIO_GAP_STATE* st, const uint16_t* seq, size_t count, unsigned packetMs) {
    size_t i;
    for (i = 0; i < count; i++) {
        audioGapOnPacket(st, seq[i], packetMs);
    }
}

static void testNormal(void) {
    AUDIO_GAP_STATE st;
    const uint16_t seq[] = {0, 1, 2, 3};
    char line[256];

    audioGapInit(&st);
    feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
    audioGapFlush(&st, 5);
    CHECK(st.gaps == 0);
    CHECK(st.packets == 4);
    CHECK(st.recovered == 0);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) == 0);
    CHECK(audioGapDue(59999, 0) == false);
    CHECK(audioGapDue(60000, 0) == true);
}

static void testSingleLoss(void) {
    AUDIO_GAP_STATE st;
    const uint16_t seq[] = {0, 1, 3, 4};
    char line[256];

    audioGapInit(&st);
    feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
    audioGapOnRecovered(&st, 1);
    audioGapFlush(&st, 5);
    CHECK(st.gaps == 1);
    CHECK(st.bucket[0] == 0 && st.bucket[1] == 1 && st.bucket[2] == 0 && st.bucket[3] == 0);
    CHECK(st.packets == 4);
    CHECK(st.recovered == 1);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) > 0);
    CHECK(strstr(line, "[VIPLE-AUDIO-GAP] 60s: gaps=1 (le4=0 le8=1 le20=0 gt20=0) packets=4 recovered=1 ml=0") != NULL);
    CHECK(strstr(line, "(final)") == NULL);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), true) > 0);
    CHECK(strstr(line, " (final)") != NULL);
}

static void testConsecutiveLoss(void) {
    AUDIO_GAP_STATE st;
    const uint16_t seq[] = {0, 1, 4, 5, 6, 7, 8};
    char line[256];

    audioGapInit(&st);
    feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
    audioGapFlush(&st, 5);
    // 缺 2、3 共 2 包 × 5 ms = 10 ms -> 8～20 桶
    CHECK(st.gaps == 1);
    CHECK(st.bucket[2] == 1);
    CHECK(st.packets == 7);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) > 0);
    CHECK(strstr(line, "gaps=1 (le4=0 le8=0 le20=1 gt20=0) packets=7") != NULL);

    // 邊界：1 包 5 ms＝8 以內；4 包 20 ms＝20 以內；5 包 25 ms＝20 以上
    {
        const uint16_t one[] = {0, 2};
        audioGapInit(&st);
        feed(&st, one, 2, 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1 && st.bucket[1] == 1);
    }
    {
        const uint16_t four[] = {0, 5};
        audioGapInit(&st);
        feed(&st, four, 2, 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1 && st.bucket[2] == 1);
    }
    {
        const uint16_t five[] = {0, 6};
        audioGapInit(&st);
        feed(&st, five, 2, 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1 && st.bucket[3] == 1);
    }
    // 10 ms 封包長度：1 包 10 ms、2 包 20 ms 都在 8～20 桶，3 包 30 ms 才是 >20
    {
        const uint16_t one[] = {0, 2};
        audioGapInit(&st);
        feed(&st, one, 2, 10);
        audioGapFlush(&st, 10);
        CHECK(st.gaps == 1 && st.bucket[2] == 1);
    }
    {
        const uint16_t two[] = {0, 3};
        audioGapInit(&st);
        feed(&st, two, 2, 10);
        audioGapFlush(&st, 10);
        CHECK(st.gaps == 1 && st.bucket[2] == 1);
    }
    {
        const uint16_t three[] = {0, 4};
        audioGapInit(&st);
        feed(&st, three, 2, 10);
        audioGapFlush(&st, 10);
        CHECK(st.gaps == 1 && st.bucket[3] == 1);
    }
    CHECK(audioGapBucketForMs(1, 4) == 0);
    CHECK(audioGapBucketForMs(1, 5) == 1);
    CHECK(audioGapBucketForMs(2, 4) == 1);
    CHECK(audioGapBucketForMs(2, 5) == 2);
    CHECK(audioGapBucketForMs(4, 5) == 2);
    CHECK(audioGapBucketForMs(5, 5) == 3);
}

static void testOutOfOrder(void) {
    AUDIO_GAP_STATE st;
    const uint16_t seq[] = {0, 2, 1, 3, 5, 4};
    char line[256];

    audioGapInit(&st);
    feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
    audioGapFlush(&st, 5);
    // 晚到的 1、4 補回缺口，不可以算成掉包
    CHECK(st.gaps == 0);
    CHECK(st.packets == 6);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) == 0);

    // 更大的亂序：4 先到，2、3、1 才到，仍然沒有掉包
    {
        const uint16_t later[] = {10, 14, 12, 13, 11};
        audioGapInit(&st);
        feed(&st, later, sizeof(later) / sizeof(later[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 0);
        CHECK(st.packets == 5);
    }

    // 缺口真的沒補：缺 3 被晚到的 2 補回一部分，只剩一個缺口
    {
        const uint16_t partial[] = {0, 1, 4, 2, 5};
        audioGapInit(&st);
        feed(&st, partial, sizeof(partial) / sizeof(partial[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1);
        CHECK(st.bucket[1] == 1);
        CHECK(st.packets == 5);
    }
}

static void testWrap(void) {
    AUDIO_GAP_STATE st;
    const uint16_t normal[] = {65534, 65535, 0, 1};
    char line[256];

    audioGapInit(&st);
    feed(&st, normal, sizeof(normal) / sizeof(normal[0]), 5);
    audioGapFlush(&st, 5);
    CHECK(st.gaps == 0);
    CHECK(st.packets == 4);

    // 跨回繞缺 2 包（65535、0），2 × 5 ms = 10 ms
    {
        const uint16_t loss[] = {65534, 1};
        audioGapInit(&st);
        feed(&st, loss, 2, 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1);
        CHECK(st.bucket[2] == 1);
        CHECK(st.packets == 2);
        CHECK(audioGapFormatLine(&st, line, sizeof(line), false) > 0);
        CHECK(strstr(line, "le20=1") != NULL);
    }
    // 亂序跨回繞：65535 晚一點才到，不算掉
    {
        const uint16_t ooo[] = {65534, 1, 0, 65535, 2};
        audioGapInit(&st);
        feed(&st, ooo, sizeof(ooo) / sizeof(ooo[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 0);
        CHECK(st.packets == 5);
    }
}

static void testDuplicate(void) {
    AUDIO_GAP_STATE st;
    const uint16_t seq[] = {0, 1, 1, 2, 2, 3};
    char line[256];

    audioGapInit(&st);
    feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
    audioGapFlush(&st, 5);
    CHECK(st.gaps == 0);
    CHECK(st.packets == 4);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) == 0);

    // 重複一個已算過的舊包、與重複一個還在重排窗裡的未來包
    {
        const uint16_t oldDup[] = {10, 11, 12, 10, 11, 13};
        audioGapInit(&st);
        feed(&st, oldDup, sizeof(oldDup) / sizeof(oldDup[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 0);
        CHECK(st.packets == 4);
    }
    {
        const uint16_t futureDup[] = {10, 12, 12, 11, 13};
        audioGapInit(&st);
        feed(&st, futureDup, sizeof(futureDup) / sizeof(futureDup[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 0);
        CHECK(st.packets == 4);
    }
}

static void testLargeGapAndWindowReset(void) {
    AUDIO_GAP_STATE st;
    const uint16_t jump[] = {0, 1000};
    char line[256];

    audioGapInit(&st);
    audioGapSetMultiLink(&st, true);
    feed(&st, jump, 2, 5);
    audioGapFlush(&st, 5);
    // 缺 1..999 共 999 包，一次連續缺口
    CHECK(st.gaps == 1);
    CHECK(st.bucket[3] == 1);
    CHECK(st.packets == 2);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) > 0);
    CHECK(strstr(line, "gaps=1 (le4=0 le8=0 le20=0 gt20=1) packets=2 recovered=0 ml=1") != NULL);

    audioGapResetWindow(&st);
    CHECK(st.gaps == 0 && st.packets == 0 && st.recovered == 0);
    CHECK(audioGapFormatLine(&st, line, sizeof(line), false) == 0);

    // 重置後追蹤從原本的 nextSeq 繼續，不重算上一窗
    {
        const uint16_t more[] = {1001, 1002};
        feed(&st, more, sizeof(more) / sizeof(more[0]), 5);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 0);
        CHECK(st.packets == 2);
    }

    // 這窗有缺口就只算這窗的 packets／recovered
    {
        const uint16_t seq[] = {2000, 2002};
        audioGapInit(&st);
        feed(&st, seq, sizeof(seq) / sizeof(seq[0]), 5);
        audioGapOnRecovered(&st, 3);
        audioGapFlush(&st, 5);
        CHECK(st.gaps == 1 && st.bucket[1] == 1 && st.packets == 2 && st.recovered == 3);
    }
}

int main(void) {
    testNormal();
    testSingleLoss();
    testConsecutiveLoss();
    testOutOfOrder();
    testWrap();
    testDuplicate();
    testLargeGapAndWindowReset();
    printf("audio_gap_log: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
