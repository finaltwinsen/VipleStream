// §REVIEW-1213 H1：nanors invert_mat 越界寫入的回歸測試。
//
// 情境：data shard 數＝parity shard 數（W＝ds＝ps）且 data 全部遺失。
// 舊版 invert_mat 在 x＝W-1 時 scal(..., W) 會多乘 W-1 個 byte，
// 剛好寫出 reed_solomon_bufsize() 配置的尾端。
//
// 做法：用 reed_solomon_new_static() 把 rs 放在「剛好 bufsize」的緩衝區，
// 後面接一段非零的 canary；解碼後檢查 canary 沒被動過、資料完全還原。
// 也可以用 -fsanitize=address 編（run.sh 的 asan 模式），此時 rs 改用
// malloc 剛好 bufsize 的大小，ASan 會直接抓到越界。
//
// 另外驗證：
//   - parity 不夠（gaps > ps）時回 -1，而不是走進 invert_mat。
//   - nr_shards 比 ts 大時，不會把 ts 之後的 shard 當成 parity 用。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rs.c"

#define CANARY_LEN 256
#define CANARY_BYTE 0xA5
#define BS 64

static int g_fail = 0;

static void fill_data(uint8_t **shards, int ds, int seed)
{
    for (int i = 0; i < ds; i++)
        for (int b = 0; b < BS; b++)
            shards[i][b] = (uint8_t)((i * 131 + b * 7 + seed * 17 + 1) & 0xFF);
}

// 回傳 0 = 通過
static int run_case(int ds, int ps, int lostData, int lostParity)
{
    size_t bufsize = reed_solomon_bufsize(ds, ps);
#ifdef USE_ASAN_MALLOC
    uint8_t *buf = malloc(bufsize);   // ASan 會抓到任何越界寫入
#else
    uint8_t *buf = malloc(bufsize + CANARY_LEN);
    memset(buf + bufsize, CANARY_BYTE, CANARY_LEN);
#endif
    reed_solomon *rs = reed_solomon_new_static(buf, bufsize, ds, ps);
    if (!rs) {
        printf("FAIL ds=%d ps=%d: reed_solomon_new_static 回 NULL\n", ds, ps);
        free(buf);
        return 1;
    }
#ifndef USE_ASAN_MALLOC
    // new_static 會 memset 整個 len（bufsize），canary 要在之後才寫才準
    memset(buf + bufsize, CANARY_BYTE, CANARY_LEN);
#endif

    int ts = ds + ps;
    uint8_t **shards = calloc(ts, sizeof(uint8_t *));
    uint8_t **orig = calloc(ds, sizeof(uint8_t *));
    for (int i = 0; i < ts; i++)
        shards[i] = calloc(1, BS);
    for (int i = 0; i < ds; i++)
        orig[i] = calloc(1, BS);

    fill_data(shards, ds, ds + ps);
    for (int i = 0; i < ds; i++)
        memcpy(orig[i], shards[i], BS);

    if (reed_solomon_encode(rs, shards, ts, BS) != 0) {
        printf("FAIL ds=%d ps=%d: encode 失敗\n", ds, ps);
        return 1;
    }

    uint8_t *marks = calloc(ts, 1);
    for (int i = 0; i < lostData; i++) {
        marks[i] = 1;
        memset(shards[i], 0, BS);
    }
    for (int i = 0; i < lostParity; i++)
        marks[ds + i] = 1;

    int ret = reed_solomon_decode(rs, shards, marks, ts, BS);
    int bad = 0;
    int expectOk = (lostData + lostParity) <= ps;
    if (expectOk) {
        if (ret != 0) {
            printf("FAIL ds=%d ps=%d lost=%d+%d: decode 回 %d\n", ds, ps, lostData, lostParity, ret);
            bad = 1;
        } else {
            for (int i = 0; i < ds; i++) {
                if (memcmp(orig[i], shards[i], BS) != 0) {
                    printf("FAIL ds=%d ps=%d lost=%d+%d: data shard %d 還原錯誤\n",
                           ds, ps, lostData, lostParity, i);
                    bad = 1;
                    break;
                }
            }
        }
    } else if (ret != -1) {
        printf("FAIL ds=%d ps=%d lost=%d+%d: parity 不足卻回 %d\n", ds, ps, lostData, lostParity, ret);
        bad = 1;
    }

#ifndef USE_ASAN_MALLOC
    for (int i = 0; i < CANARY_LEN; i++) {
        if (buf[bufsize + i] != CANARY_BYTE) {
            printf("FAIL ds=%d ps=%d lost=%d+%d: 配置尾端之後第 %d byte 被改寫（越界寫入）\n",
                   ds, ps, lostData, lostParity, i);
            bad = 1;
            break;
        }
    }
#endif

    for (int i = 0; i < ts; i++)
        free(shards[i]);
    for (int i = 0; i < ds; i++)
        free(orig[i]);
    free(shards);
    free(orig);
    free(marks);
    free(buf);
    return bad;
}

// nr_shards > ts：多出來的 shard 不可被當成 parity（rowperm 會超出 ps）。
static int run_oversized_nr_shards(void)
{
    int ds = 4, ps = 2, ts = 6, extra = 4;
    size_t bufsize = reed_solomon_bufsize(ds, ps);
    uint8_t *buf = malloc(bufsize + CANARY_LEN);
    reed_solomon *rs = reed_solomon_new_static(buf, bufsize, ds, ps);
    memset(buf + bufsize, CANARY_BYTE, CANARY_LEN);
    uint8_t *shards[10];
    for (int i = 0; i < ts + extra; i++)
        shards[i] = calloc(1, BS);
    fill_data(shards, ds, 3);
    reed_solomon_encode(rs, shards, ts, BS);
    // 遺失 3 個 data（> ps），parity 都在；ts 之後的 shard 標成「有」
    uint8_t marks[10] = { 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
    int ret = reed_solomon_decode(rs, shards, marks, ts + extra, BS);
    int bad = 0;
    if (ret != -1) {
        printf("FAIL nr_shards>ts：parity 不足卻回 %d\n", ret);
        bad = 1;
    }
    for (int i = 0; i < CANARY_LEN; i++) {
        if (buf[bufsize + i] != CANARY_BYTE) {
            printf("FAIL nr_shards>ts：配置尾端被改寫\n");
            bad = 1;
            break;
        }
    }
    for (int i = 0; i < ts + extra; i++)
        free(shards[i]);
    free(buf);
    return bad;
}

int main(void)
{
    int cases = 0;
    // H1 的主情境：ds == ps，data 全遺失（N=1..127）
    for (int n = 1; n <= 127; n++) {
        g_fail += run_case(n, n, n, 0);
        cases++;
    }
    // 一般情境：各種 ds/ps 組合、部分遺失、含 parity 遺失、以及 parity 不足
    int combos[][2] = { { 4, 2 }, { 10, 3 }, { 3, 10 }, { 20, 20 }, { 64, 32 }, { 100, 100 }, { 1, 1 }, { 200, 55 } };
    for (unsigned c = 0; c < sizeof(combos) / sizeof(combos[0]); c++) {
        int ds = combos[c][0], ps = combos[c][1];
        for (int ld = 0; ld <= ds && ld <= ps + 1; ld++) {
            for (int lp = 0; lp <= ps && ld + lp <= ps + 1; lp++) {
                g_fail += run_case(ds, ps, ld, lp);
                cases++;
            }
        }
    }
    g_fail += run_oversized_nr_shards();
    cases++;

    if (g_fail) {
        printf("nanors_fec: %d/%d 失敗\n", g_fail, cases);
        return 1;
    }
    printf("nanors_fec: PASS（%d 組）\n", cases);
    return 0;
}
