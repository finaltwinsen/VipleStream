// VipleStream：場次存活與輸入座標的幾個小判斷，寫成不碰全域狀態的 inline 函式，
// 讓 ControlStream.c／VideoStream.c／InputStream.c 與離線測試（tests/stream_guards/）用同一份。
//
//   §CTRL-ALIVE-VIDEO     多連線的存活判斷加計「最近收到影像封包」
//   §CTRL-RECONNECT-DROP  控制連線重連期間，送不出去的 IDR／RFI／LTR ACK 丟掉，不結束整場
//   §FIRST-FRAME-STALL    第一張完整畫面之前影像就停住：逾時結束
//   §MOUSE-ABS-EDGE       LiSendMouseMoveAsMousePositionEvent 的存入與還原用同一個寬
#pragma once

#include <stdbool.h>
#include <stdint.h>

// ── §CTRL-ALIVE-VIDEO ──
// 多久內收過影像封包就算「還有路通到 host」。和連線層的 PONG 逾時（VRML_CONFIRM_TIMEOUT_MS）同一個值。
#define SG_VIDEO_ALIVE_MS 1000u

// 影像接收執行緒記時刻用：PltGetMillis 的低 32 位元，0 保留給「這一場還沒收過」
static inline uint32_t sgStampMs(uint64_t nowMs) {
    const uint32_t v = (uint32_t)nowMs;
    return v == 0 ? 1u : v;
}

// lastRxMs 是 sgStampMs 記下的值（0＝沒收過）。差值用無號減法，計時器迴繞無妨。
// 另一條執行緒剛寫入的時刻可能比 nowMs 新（差值變成很大的數）：那就是剛收到。
static inline bool sgVideoRecent(uint32_t lastRxMs, uint32_t nowMs, uint32_t windowMs) {
    uint32_t age;
    if (lastRxMs == 0) {
        return false;
    }
    age = nowMs - lastRxMs;
    if (age >= 0x80000000u) {
        return true;
    }
    return age < windowMs;
}

// 多連線「還活著」：這一場有開多連線、有連線，而且（有一條最近收過 PONG，或最近收過影像封包）。
// 只看 PONG 時，PONG 連掉幾個（1 秒）就被當成全斷，影像其實還在到。
static inline bool sgLinksAlive(bool multilinkSession, int linkCount, bool anyConfirmed, bool videoRecent) {
    return multilinkSession && linkCount > 0 && (anyConfirmed || videoRecent);
}

// ── §CTRL-RECONNECT-DROP ──
// IDR 請求／RFI／LTR ACK 從 ENet 送不出去之後怎麼辦
#define SG_SENDFAIL_DROP      0  // 這一則丟掉，場次繼續
#define SG_SENDFAIL_QUIC      1  // 改走 QUIC
#define SG_SENDFAIL_TERMINATE 2  // 結束這一場

// quicFallback：QUIC 可當控制通道；linksAlive：sgLinksAlive；reconnecting：控制連線正在重連
//（接收執行緒的重連迴圈在跑）。重連期間由重連迴圈決定要不要結束（別的傳輸連續 2 秒都不通才結束），
// 這裡不可以因為一則訊息送不出去就先結束。
static inline int sgCtrlSendFailAction(bool quicFallback, bool linksAlive, bool reconnecting) {
    if (quicFallback) {
        return SG_SENDFAIL_QUIC;
    }
    if (linksAlive || reconnecting) {
        return SG_SENDFAIL_DROP;
    }
    return SG_SENDFAIL_TERMINATE;
}

// ── §FIRST-FRAME-STALL ──
// 已經收過影像封包、還沒有任何一張完整畫面，而且從第一個封包算起超過 timeoutMs。
// 收得到封包與收不到封包（接收逾時）兩條路都用它：原本只有收到封包時才檢查，影像停住就永遠等下去。
static inline bool sgFirstFrameTimedOut(bool receivedData, bool receivedFullFrame,
                                        uint64_t firstDataMs, uint64_t nowMs, uint32_t timeoutMs) {
    if (!receivedData || receivedFullFrame) {
        return false;
    }
    return nowMs >= firstDataMs && nowMs - firstDataMs >= timeoutMs;
}

// ── §MOUSE-ABS-EDGE ──
// 絕對座標 pos（參考寬 ref）存成 0～1 的比例：0＝最左、1＝最右一格（ref-1）
static inline float sgAbsToFraction(int pos, int ref) {
    if (ref <= 1) {
        return 0.0f;
    }
    if (pos < 0) {
        pos = 0;
    }
    else if (pos > ref - 1) {
        pos = ref - 1;
    }
    return (float)pos / (float)(ref - 1);
}

// 比例還原成座標。存入時除以 ref-1，還原也要乘 ref-1（四捨五入）：原本乘 ref，貼右緣時還原成 ref，
// 往回移 1 格又被夾回最右一格，游標離不開邊緣；其他位置則每次往右下偏。
static inline int sgAbsFromFraction(float frac, int ref) {
    if (ref <= 1 || !(frac > 0.0f)) {
        return 0;
    }
    if (frac >= 1.0f) {
        return ref - 1;
    }
    return (int)(frac * (float)(ref - 1) + 0.5f);
}

// 從目前的比例位置移動 delta 之後的新座標，夾在 0～ref-1
static inline int sgAbsMove(float frac, int delta, int ref) {
    const int maxPos = ref > 1 ? ref - 1 : 0;
    int pos = sgAbsFromFraction(frac, ref) + delta;
    if (pos < 0) {
        pos = 0;
    }
    else if (pos > maxPos) {
        pos = maxPos;
    }
    return pos;
}
