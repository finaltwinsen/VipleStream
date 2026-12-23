// StreamGuards.h 的單元測試，加上一個「控制連線重連中、兩條連線同時停頓」的時間軸模型。
//
// 模型不是實測：它把 ControlStream.c 裡三個決定點照程式的寫法排在同一條時間軸上，判斷本身呼叫的是
// StreamGuards.h 的真函式——
//   (1) 多連線存活 vrLinksAlive()                      ＝ sgLinksAlive(PONG 1 秒內、影像 1 秒內；PONG 停 15 秒以上影像不算)
//   (2) IDR 請求送不出去 ctrlSendFailAction()          ＝ sgCtrlSendFailAction
//       （§CTRL-SENDFAIL-GRACE：ENet 還沒逾時、兩條連線只是同時停頓 1～2 秒時只丟掉這一則）
//   (3) 重連迴圈的收尾（別的傳輸連續 2 秒不通就結束）  ＝ 這裡的 reconnLoopTick，照 controlReceiveThreadFunc 的寫法
// 沒有 ENet、沒有真的 socket；端到端要用模擬頭盔＋host 的 vr_multilink_fault 驗。
//
// §FEC-STATUS-FAST 的限速（sgFecFastBudget）另有一個時間軸模型：比「收不齊的幀的回報在 client 裡等多久才送出」，
// 舊的每 100 ms 一批對新的提早送。§FLAT-SPEC-LOSS 接上真佇列的測試在 test_spec_loss.c。
#include "StreamGuards.h"

#include <stdio.h>
#include <string.h>

static int g_fail;
static int g_checks;

#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

// ── sgStampMs／sgVideoRecent ──
static void testVideoRecent(void) {
    CHECK(sgStampMs(0) == 1);
    CHECK(sgStampMs(0x100000000ull) == 1);       // 低 32 位元剛好是 0
    CHECK(sgStampMs(12345) == 12345);
    CHECK(sgStampMs(0x1FFFFFFFFull) == 0xFFFFFFFFu);

    CHECK(!sgVideoRecent(0, 5000, 1000));        // 沒收過
    CHECK(sgVideoRecent(5000, 5000, 1000));      // 同一毫秒
    CHECK(sgVideoRecent(4001, 5000, 1000));      // 999 ms 前
    CHECK(!sgVideoRecent(4000, 5000, 1000));     // 剛好 1000 ms：不算
    CHECK(!sgVideoRecent(1, 5000, 1000));
    CHECK(sgVideoRecent(5003, 5000, 1000));      // 另一條執行緒剛寫入、比 now 新
    CHECK(sgVideoRecent(0xFFFFFF00u, 0x00000010u, 1000));   // 計時器迴繞：0x110 ms 前
    CHECK(!sgVideoRecent(0xFFFFF000u, 0x00000010u, 1000));  // 迴繞：0x1010 ms 前
    CHECK(!sgVideoRecent(5000, 5000, 0));        // 視窗 0：永遠不算
}

// ── sgLinksAlive ──
static void testLinksAlive(void) {
    CHECK(!sgLinksAlive(false, 2, true, true, 0));  // 不是多連線場次
    CHECK(!sgLinksAlive(true, 0, true, true, 0));   // 沒有連線（單一路徑的 VR）：影像不算
    CHECK(!sgLinksAlive(true, 2, false, false, 0));
    CHECK(sgLinksAlive(true, 2, true, false, 0));   // 原本的規則
    CHECK(sgLinksAlive(true, 2, false, true, 1500)); // PONG 都掉了但影像還在到
    CHECK(sgLinksAlive(true, 1, true, true, 0));
    // §CTRL-LINKS-STALE：只靠影像撐著有上限
    CHECK(sgLinksAlive(true, 2, false, true, (int)SG_LINKS_VIDEO_ONLY_MAX_MS - 1));
    CHECK(!sgLinksAlive(true, 2, false, true, (int)SG_LINKS_VIDEO_ONLY_MAX_MS));
    CHECK(!sgLinksAlive(true, 2, false, true, 60000));
    CHECK(sgLinksAlive(true, 2, false, true, -1));   // 沒有連線收過 PONG：照原本的規則
    CHECK(sgLinksAlive(true, 2, true, false, 60000)); // 有已確認的連線：不看 quiet
}

// ── §CTRL-STALE-ENET ──
static void testCtrlEnetStale(void) {
    const int q = (int)SG_CTRL_STALE_PONG_MS;
    const uint32_t r = SG_CTRL_STALE_ENET_RTT_MS;
    CHECK(sgCtrlEnetStale(true, false, q, true, r));              // 2.0.441 B6s 的樣子
    CHECK(sgCtrlEnetStale(true, false, 60000, true, 30000));
    // §CTRL-LAG-ENET：連線有回應、ENet RTT 膨脹（2.0.442 B6s drop1 之後 36854 ms）
    CHECK(sgCtrlEnetLagging(true, false, 300, true, 36854, 0));
    CHECK(!sgCtrlEnetLagging(true, false, 300, true, 4000, 0));    // RTT 還沒到 5 秒、ACK 也有在到
    CHECK(!sgCtrlEnetLagging(true, false, 2500, true, 36854, 0));  // 連線也安靜了：交給 sgCtrlEnetStale
    CHECK(!sgCtrlEnetLagging(true, true, 300, true, 36854, 0));    // 有 QUIC
    CHECK(!sgCtrlEnetLagging(false, false, 300, true, 36854, 0));  // 不是多連線場次
    CHECK(!sgCtrlEnetLagging(true, false, -1, true, 36854, 0));    // 從沒收過 PONG
    // §CTRL-LAG-ACK（2.0.445 drop1）：限速解除後連線馬上有 PONG，ENet 卻 10 秒收不到 ACK、RTT 凍在 3672 ms（沒有 ACK 就不更新）
    CHECK(sgCtrlEnetLagging(true, false, 300, true, 3672, (int)SG_CTRL_LAG_ACK_QUIET_MS));
    CHECK(!sgCtrlEnetLagging(true, false, 300, true, 3672, (int)SG_CTRL_LAG_ACK_QUIET_MS - 1)); // ACK 安靜得還不夠久
    CHECK(!sgCtrlEnetLagging(true, false, 300, true, 3672, -1));     // 還沒收過 ACK（剛連上）：只看 RTT
    CHECK(!sgCtrlEnetLagging(true, false, 2500, true, 3672, 30000)); // 連線也安靜：不是這條規則
    CHECK(!sgCtrlEnetLagging(true, false, 300, false, 3672, 30000)); // ENet 不是連線狀態
    // 正常時 ENet 每 500 ms 沒收到東西就送 ping，ACK 安靜門檻要遠大於 ping 間隔
    CHECK(SG_CTRL_LAG_ACK_QUIET_MS >= 4u * 500u);
    CHECK(!sgCtrlEnetStale(false, false, q, true, r));            // 不是多連線場次
    CHECK(!sgCtrlEnetStale(true, true, q, true, r));              // QUIC 活著：交給 QUIC
    CHECK(!sgCtrlEnetStale(true, false, q - 1, true, r));         // PONG 停得還不夠久（短暫限速）
    CHECK(!sgCtrlEnetStale(true, false, -1, true, r));            // 沒有連線收過 PONG
    CHECK(!sgCtrlEnetStale(true, false, q, true, r - 1));         // ENet 的 RTT 正常：只是 PONG 斷，ENet 沒事
    CHECK(!sgCtrlEnetStale(true, false, q, false, 30000));        // ENet 沒有有效的 RTT（重連中）
    // 先重連、再由存活判斷收尾：重連的時刻要比「影像不再算數」早
    CHECK(SG_CTRL_STALE_PONG_MS < SG_LINKS_VIDEO_ONLY_MAX_MS);
}

// ── §CTRL-HOST-GONE ──
static void testCtrlHostGone(void) {
    SG_CTRL_GONE s;
    sgCtrlGoneReset(&s);
    CHECK(sgCtrlGoneHeldMs(&s, 1000) == -1);
    // 往返 1 ms 的帶旗標 PONG 每 250 ms 一個：1 秒後成立
    sgCtrlGoneOnPong(&s, true, 1000, false, 10000);
    CHECK(sgCtrlGoneHeldMs(&s, 10000) == 0);
    sgCtrlGoneOnPong(&s, true, 1000, false, 10250);
    sgCtrlGoneOnPong(&s, true, 1000, false, 10500);
    sgCtrlGoneOnPong(&s, true, 1000, false, 10750);
    CHECK(sgCtrlGoneHeldMs(&s, 10999) == 999);
    CHECK(!sgCtrlHostGone(true, sgCtrlGoneHeldMs(&s, 10999), 10999, 0));
    sgCtrlGoneOnPong(&s, true, 1000, false, 11000);
    CHECK(sgCtrlHostGone(true, sgCtrlGoneHeldMs(&s, 11000), 11000, 0));
    CHECK(!sgCtrlHostGone(false, sgCtrlGoneHeldMs(&s, 11000), 11000, 0));    // 不是多連線場次
    CHECK(!sgCtrlHostGone(true, sgCtrlGoneHeldMs(&s, 11000), 11000, 8000));  // 上次重連才 3 秒前
    CHECK(!sgCtrlHostGone(true, 1000, 8000 + SG_CTRL_GONE_MIN_GAP_MS - 1, 8000));
    CHECK(sgCtrlHostGone(true, 1000, 8000 + SG_CTRL_GONE_MIN_GAP_MS, 8000));
    CHECK(!sgCtrlHostGone(true, -1, 20000, 0));                               // 沒有連線在說
    // 旗標停了（PONG 也停了）：SG_CTRL_GONE_FRESH_MS 之後不再算
    CHECK(sgCtrlGoneHeldMs(&s, 11000 + SG_CTRL_GONE_FRESH_MS) >= 0);
    CHECK(sgCtrlGoneHeldMs(&s, 11000 + SG_CTRL_GONE_FRESH_MS + 1) == -1);
    // 沒帶旗標的 PONG（舊 host，或 host 的控制連線回來了）：歸零
    sgCtrlGoneOnPong(&s, false, 1000, false, 11250);
    CHECK(sgCtrlGoneHeldMs(&s, 11250) == -1);
    // 出口佇列裡的舊 PONG（往返好幾秒）：不開始、不打斷
    sgCtrlGoneReset(&s);
    sgCtrlGoneOnPong(&s, true, 4000000, false, 20000);
    CHECK(sgCtrlGoneHeldMs(&s, 20000) == -1);
    sgCtrlGoneOnPong(&s, true, 2000, false, 20100);
    sgCtrlGoneOnPong(&s, true, SG_CTRL_GONE_PONG_RTT_MS * 1000u, false, 20300);  // 剛好 1 秒：不算
    sgCtrlGoneOnPong(&s, true, 2000, false, 20600);
    sgCtrlGoneOnPong(&s, true, 2000, false, 21100);
    CHECK(sgCtrlGoneHeldMs(&s, 21100) == 1000);
    // 重連之前送出的 PING 換回來的 PONG：不看（不開始，也不把正在累積的打斷）
    sgCtrlGoneReset(&s);
    sgCtrlGoneOnPong(&s, true, 1000, true, 30000);
    CHECK(sgCtrlGoneHeldMs(&s, 30000) == -1);
    sgCtrlGoneOnPong(&s, true, 1000, false, 30100);
    sgCtrlGoneOnPong(&s, false, 1000, true, 30200);
    CHECK(sgCtrlGoneHeldMs(&s, 30200) == 100);
    // 32 位元微秒時戳的先後
    CHECK(sgUs32AtOrAfter(100, 100));
    CHECK(sgUs32AtOrAfter(101, 100));
    CHECK(!sgUs32AtOrAfter(99, 100));
    CHECK(sgUs32AtOrAfter(5, 0xFFFFFFF0u));   // 迴繞
    CHECK(!sgUs32AtOrAfter(0xFFFFFFF0u, 5));
    // 時刻 0 也要能當開始
    sgCtrlGoneReset(&s);
    sgCtrlGoneOnPong(&s, true, 1000, false, 0);
    CHECK(s.sinceMs != 0);
}

// §CTRL-HOST-GONE 的時間軸模型：host 出口 0.1 Mbps 阻塞 0～7000 ms、host 在 5500 ms 丟掉控制連線（2.0.446 實機的樣子）。
// client 每 250 ms 送 PING、host 立刻回 PONG；PONG 在出口佇列裡依序排隊，佇列在解除後 2 秒內清完
//（送出時刻 s 的 PONG 在 7000＋2000×s／9000 送達，9000 之後的不排隊）。回傳 client 決定重連的時刻（-1＝沒有）。
// newHost＝PONG 帶旗標（舊 host 一律不帶）。
static int ctrlGoneTimeline(bool newHost) {
    SG_CTRL_GONE s;
    uint64_t lastTrigger = 0;
    int t;
    sgCtrlGoneReset(&s);
    for (t = 0; t <= 30000; t += 5) {
        int send;
        // 這 5 ms 內送達的 PONG
        for (send = 0; send <= t; send += 250) {
            const int deliver = send < 9000 ? 7000 + (int)(2000LL * send / 9000) : send + 1;
            if (deliver > t - 5 && deliver <= t) {
                const bool flagged = newHost && send >= 5500;
                sgCtrlGoneOnPong(&s, flagged, (uint32_t)(deliver - send) * 1000u, false, (uint64_t)t);
            }
        }
        if (t % 250 == 0 && sgCtrlHostGone(true, sgCtrlGoneHeldMs(&s, (uint64_t)t), (uint64_t)t, lastTrigger)) {
            return t;
        }
    }
    return -1;
}

// §CTRL-FLAT-GRACE 的時間軸模型：單一路徑 2D。
// disconnectAtMs：控制連線斷掉的時刻；resumeVideoAtMs：影像恢復／持續進來的時刻（-1＝一直沒有）；
// reconnectAtMs >= 0：那一刻重連成功（host 出口阻塞解除）；-1：一直連不回來（真的斷線）。
// 回傳結束場次的時刻（ms）；-1＝場次活著。
static int flatCtrlTimeline(int disconnectAtMs, int resumeVideoAtMs, int reconnectAtMs) {
    int t;
    int lastVideo = resumeVideoAtMs;
    for (t = 0; t <= 25000; t += 100) {
        if (reconnectAtMs >= 0 && t >= reconnectAtMs) {
            return -1;
        }
        if (resumeVideoAtMs >= 0 && t >= resumeVideoAtMs) {
            lastVideo = t;  // 影像持續進來
        }
        if (t >= disconnectAtMs) {
            const uint32_t videoAgeMs = lastVideo < 0 ? UINT32_MAX : (uint32_t)(t - lastVideo);
            if (sgCtrlDownTerminate(true, (uint64_t)disconnectAtMs, 0, (uint64_t)t, videoAgeMs)) {
                return t;
            }
        }
    }
    return -1;
}

static void testFlatCtrlGrace(void) {
    // 只有「沒有 VR、沒有多連線、沒有 QUIC」的 2D 場次適用
    CHECK(sgFlatCtrlSession(false, false, false));
    CHECK(!sgFlatCtrlSession(true, false, false));   // 單一路徑 VR：既有行為
    CHECK(!sgFlatCtrlSession(false, true, false));   // 平面多連線
    CHECK(!sgFlatCtrlSession(false, false, true));   // QUIC 可當控制通道

    // A. host 出口阻塞 7 秒：10 秒時控制連線才逾時（影像已經回來 3 秒），重連成功 → 場次不能結束
    CHECK(flatCtrlTimeline(10000, 7000, 10000) < 0);
    // B. 真的斷線：控制連線 10 秒逾時，影像也一直沒回來 → 當下就結束（不會多等 10 秒）
    CHECK(flatCtrlTimeline(10000, -1, -1) == 10000);
    // C. 控制連線斷了、影像一直在到（只有控制路徑壞）：最多等到 10 秒上限
    CHECK(flatCtrlTimeline(10000, 0, -1) == 20000);

    // 影像年齡：0＝還沒收過；另一條執行緒剛寫入（比 now 新）當成 0；計時器迴繞
    CHECK(sgAgeMs(0, 12345) == UINT32_MAX);
    CHECK(sgAgeMs(12345, 12345) == 0);
    CHECK(sgAgeMs(12000, 12345) == 345);
    CHECK(sgAgeMs(12346, 12345) == 0);
    CHECK(sgAgeMs(0xFFFFFF00u, 0x00000010u) == 0x110u);

    // 期限邊界
    CHECK(!sgCtrlDownTerminate(true, 0, 0, SG_FLAT_CTRL_GRACE_MS - 1, 0));
    CHECK(sgCtrlDownTerminate(true, 0, 0, SG_FLAT_CTRL_GRACE_MS, 0));
    CHECK(!sgCtrlDownTerminate(true, 0, 0, SG_FLAT_CTRL_NO_VIDEO_MS - 1, SG_FLAT_CTRL_NO_VIDEO_MS - 1));
    CHECK(sgCtrlDownTerminate(true, 0, 0, SG_FLAT_CTRL_NO_VIDEO_MS - 1, SG_FLAT_CTRL_NO_VIDEO_MS));
    CHECK(!sgCtrlDownTerminate(true, 5000, 0, 6000, 0));   // 時間倒退不算滿
    // 非單一路徑的場次維持原本的「其他傳輸連續 2 秒不通才結束」
    CHECK(!sgCtrlDownTerminate(false, 0, 0, 999999, UINT32_MAX));    // 還沒開始計時
    CHECK(!sgCtrlDownTerminate(false, 0, 1000, 2999, UINT32_MAX));
    CHECK(sgCtrlDownTerminate(false, 0, 1000, 3000, UINT32_MAX));
    // 單一路徑的寬限要比 client 的重連嘗試（5 秒一輪＋退避）長，又不能無限
    CHECK(SG_FLAT_CTRL_GRACE_MS >= 10000u);
    CHECK(SG_FLAT_CTRL_GRACE_MS <= 15000u);
    CHECK(SG_FLAT_CTRL_NO_VIDEO_MS > 3000u);   // 蓋得住「阻塞解除後影像已經回來 3 秒」
    CHECK(SG_FLAT_CTRL_NO_VIDEO_MS < SG_FLAT_CTRL_GRACE_MS);
}

static void testCtrlHostGoneTimeline(void) {
    const int tNew = ctrlGoneTimeline(true);
    const int tOld = ctrlGoneTimeline(false);
    printf("  ctrl-gone: egress choked 0-7000 ms, host drops ENet at 5500 ms -> new host: reconnect at %d ms (%.1f s after the clear); old host: %s\n",
           tNew, (tNew - 7000) / 1000.0, tOld < 0 ? "never (unchanged)" : "TRIGGERED");
    CHECK(tNew > 7000);            // 阻塞中不動
    CHECK(tNew - 7000 <= 4000);    // 解除後 4 秒內
    CHECK(tOld == -1);             // 舊 host 不帶旗標：照舊
}

// ── §RTT-LINK-MIN ──
static void testRecoveryRttMin(void) {
    CHECK(sgRecoveryRttMin(10261, 1) == 1);     // 2.0.441 B2s：ENet 被舊 ACK 拖在 10 秒，PONG 1 ms
    CHECK(sgRecoveryRttMin(3, 40) == 3);        // ENet 比較小：照用 ENet
    CHECK(sgRecoveryRttMin(500, -1) == 500);    // 沒有已確認的 PONG（限速中）：照用 ENet，門檻照樣放寬
    CHECK(sgRecoveryRttMin(500, 500) == 500);
    CHECK(sgRecoveryRttMin(0, 0) == 0);
}

// ── sgCtrlQuietMs／sgCtrlSendFailAction ──
static void testSendFail(void) {
    // 最近一次「還有路可通」取自影像與 PONG 較近的那個；都沒有＝UINT32_MAX
    CHECK(sgCtrlQuietMs(1500, 800) == 800);
    CHECK(sgCtrlQuietMs(800, 1500) == 800);
    CHECK(sgCtrlQuietMs(1500, -1) == 1500);            // 單一路徑：只看影像
    CHECK(sgCtrlQuietMs(UINT32_MAX, 3000) == 3000);    // 還沒收過影像：看 PONG
    CHECK(sgCtrlQuietMs(UINT32_MAX, -1) == UINT32_MAX); // 都沒有
    CHECK(sgCtrlQuietMs(0, 0) == 0);

    // 寬限的判斷：多連線活著、重連中、10 秒內還有東西到 → 只丟掉這一則
    CHECK(sgSendFailGrace(true, false, UINT32_MAX));
    CHECK(sgSendFailGrace(false, true, UINT32_MAX));
    CHECK(sgSendFailGrace(false, false, 0));
    CHECK(sgSendFailGrace(false, false, SG_CTRL_SENDFAIL_GRACE_MS - 1));
    CHECK(!sgSendFailGrace(false, false, SG_CTRL_SENDFAIL_GRACE_MS));
    CHECK(!sgSendFailGrace(false, false, UINT32_MAX));

    // QUIC 可用：一律改走 QUIC（原本的行為）
    CHECK(sgCtrlSendFailAction(true, false, false, UINT32_MAX) == SG_SENDFAIL_QUIC);
    CHECK(sgCtrlSendFailAction(true, true, false, 0) == SG_SENDFAIL_QUIC);
    CHECK(sgCtrlSendFailAction(true, false, true, 60000) == SG_SENDFAIL_QUIC);
    // 沒有 QUIC、多連線活著：丟掉（原本的行為）
    CHECK(sgCtrlSendFailAction(false, true, false, 60000) == SG_SENDFAIL_DROP);
    // 沒有 QUIC、連線看起來都不通，但控制連線正在重連：丟掉（§CTRL-RECONNECT-DROP）
    CHECK(sgCtrlSendFailAction(false, false, true, UINT32_MAX) == SG_SENDFAIL_DROP);
    // §CTRL-SENDFAIL-GRACE：兩條同斷 1.5 秒、ENet 還沒逾時：丟掉，不可結束整場
    CHECK(sgCtrlSendFailAction(false, false, false, 1500) == SG_SENDFAIL_DROP);
    CHECK(sgCtrlSendFailAction(false, false, false, SG_CTRL_SENDFAIL_GRACE_MS - 1) == SG_SENDFAIL_DROP);
    // 真的全斷超過寬限：結束（回到原本的收場）
    CHECK(sgCtrlSendFailAction(false, false, false, SG_CTRL_SENDFAIL_GRACE_MS) == SG_SENDFAIL_TERMINATE);
    CHECK(sgCtrlSendFailAction(false, false, false, 60000) == SG_SENDFAIL_TERMINATE);
    // 這一場還沒收到任何東西：照原本規則（不能無限等）
    CHECK(sgCtrlSendFailAction(false, false, false, UINT32_MAX) == SG_SENDFAIL_TERMINATE);
}

// ── sgFirstFrameTimedOut ──
static void testFirstFrame(void) {
    CHECK(!sgFirstFrameTimedOut(false, false, 0, 99999, 10000));     // 還沒收過封包：另一個計時（-100）管
    CHECK(!sgFirstFrameTimedOut(true, true, 1000, 99999, 10000));    // 已經有完整畫面
    CHECK(!sgFirstFrameTimedOut(true, false, 1000, 10999, 10000));   // 9999 ms
    CHECK(sgFirstFrameTimedOut(true, false, 1000, 11000, 10000));    // 剛好 10 秒
    CHECK(sgFirstFrameTimedOut(true, false, 1000, 60000, 10000));
    CHECK(!sgFirstFrameTimedOut(true, false, 5000, 4000, 10000));    // 時鐘比起點早（不該發生）：不結束
}

// §FIRST-FRAME-STALL 的時間軸模型：第一個影像封包之後、第一張完整畫面之前。
// packetsStopAtMs：封包停下來的時刻（-1＝一直有封包，但都是殘缺的幀）；oldRule＝只有「還有封包」那條路檢查。
// 回傳結束場次的時刻；-1＝永遠等下去。
static int firstFrameTimeline(int firstPacketAtMs, int packetsStopAtMs, int oldRule) {
    const uint64_t base = 100000;
    const uint64_t firstData = base + (uint64_t)firstPacketAtMs;
    int t;
    for (t = 0; t <= 30000; t++) {
        const uint64_t nowMs = base + (uint64_t)t;
        const int receiving = t >= firstPacketAtMs && (packetsStopAtMs < 0 || t < packetsStopAtMs);
        if (receiving) {
            // 有封包：每 8 ms 一個封包，走原本的 10 秒檢查
            if (t % 8 == 0 && sgFirstFrameTimedOut(true, false, firstData, nowMs, 10000)) {
                return t;
            }
        }
        else if (t >= firstPacketAtMs && t % 100 == 0 && !oldRule) {
            // 接收逾時（每 100 ms 一次）：影像停住也要檢查
            if (sgFirstFrameTimedOut(true, false, firstData, nowMs, 10000)) {
                return t;
            }
        }
    }
    return -1;
}

static void testFirstFrameTimeline(void) {
    // A. 封包進來 0.5 秒後停住、沒有完整畫面：10 秒（從第一個封包算）結束
    CHECK(firstFrameTimeline(1000, 1500, 0) == 11000);
    // 改動前：沒有封包就不檢查，永遠等下去
    CHECK(firstFrameTimeline(1000, 1500, 1) == -1);
    // B. 封包一直進來但都是殘缺的幀：有封包那條路 10 秒結束（新舊規則相同）
    CHECK(firstFrameTimeline(1000, -1, 0) == 11000);
    CHECK(firstFrameTimeline(1000, -1, 1) == 11000);
    // C. 完整畫面在期限前送到：不結束（receivedFullFrame=true）
    {
        const uint64_t base = 100000;
        CHECK(!sgFirstFrameTimedOut(true, true, base + 1000, base + 20000, 10000));
    }
}

// §CTRL-SENDFAIL-GRACE 的時間軸模型：控制連線的 peer 還在（ENet 還沒逾時、接收執行緒沒進重連），
// 但兩個方向都送不出去（介面一瞬間沒有路由時 sendto／enet_host_service 直接失敗）。
// 兩條資料連線在 [downFromMs, downToMs) 同時不通（downToMs=-1＝一直不通）；
// 影像接收端在斷線期間每 0.5 秒要一次 IDR（掉幀後解碼器也會要），每一次都送不出去。
// oldRule＝改動前的判斷（沒有安靜時間的寬限）。回傳結束場次的時刻；-1＝活著。
static int sendFailGraceTimeline(int downFromMs, int downToMs, int oldRule) {
    const uint64_t base = 100000;
    uint32_t lastPongMs = 0, lastVideoMs = 0;
    int t;
    for (t = 0; t <= 20000; t++) {
        const uint64_t nowMs = base + (uint64_t)t;
        const int down = t >= downFromMs && (downToMs < 0 || t < downToMs);
        bool anyConfirmed, videoRecent, alive;
        int linksQuietMs;
        uint32_t quietMs;

        if (!down && t % 100 == 0) {
            lastPongMs = sgStampMs(nowMs);
        }
        if (!down && t % 8 == 0) {
            lastVideoMs = sgStampMs(nowMs);
        }

        anyConfirmed = sgVideoRecent(lastPongMs, (uint32_t)nowMs, 1000);
        videoRecent = sgVideoRecent(lastVideoMs, (uint32_t)nowMs, SG_VIDEO_ALIVE_MS);
        linksQuietMs = lastPongMs == 0 ? -1 : (int)((uint32_t)nowMs - lastPongMs);
        alive = sgLinksAlive(true, 2, anyConfirmed, videoRecent, linksQuietMs);
        quietMs = oldRule ? UINT32_MAX : sgCtrlQuietMs(sgAgeMs(lastVideoMs, (uint32_t)nowMs), linksQuietMs);

        if (down && (t - downFromMs) % 500 == 0 && t > downFromMs) {
            if (sgCtrlSendFailAction(false, alive, false, quietMs) == SG_SENDFAIL_TERMINATE) {
                return t;
            }
        }
    }
    return -1;
}

static void testSendFailGraceTimeline(void) {
    // A. 兩條同斷 1.5 秒、控制連線沒逾時：不可結束
    CHECK(sendFailGraceTimeline(1000, 2500, 0) < 0);
    // 改動前同一個情境：影像與 PONG 都超過 1 秒沒到之後，第一次 IDR 請求就結束整場
    CHECK(sendFailGraceTimeline(1000, 2500, 1) == 2000);
    // B. 真的全斷：斷線後約 10 秒結束（和 §CTRL-FLAT-GRACE 的期限一致）
    {
        const int end = sendFailGraceTimeline(1000, -1, 0);
        CHECK(end == 11000);
    }
    // C. 斷 9 秒後恢復：還在寬限內，不結束
    CHECK(sendFailGraceTimeline(1000, 10000, 0) < 0);
    // D. 斷超過 10 秒：寬限用完就結束，不必等到永遠
    CHECK(sendFailGraceTimeline(1000, 13000, 0) == 11000);
    // 寬限的長度：要撐得住秒級停頓，也不能比真的全斷的收場拖更久
    CHECK(SG_CTRL_SENDFAIL_GRACE_MS >= 10000u);
    CHECK(SG_CTRL_SENDFAIL_GRACE_MS <= 15000u);
}

// ── §MOUSE-ABS-EDGE ──
// 改動前的算法（InputStream.c 原文）：存入除以 ref-1，還原乘 ref，夾在 0～ref
static int oldMove(float frac, int delta, int ref) {
    short oldPos = (short)(frac * ref);
    int pos = oldPos + delta;
    return pos < 0 ? 0 : (pos > ref ? ref : pos);
}
static float oldStore(int x, int ref) {
    int c = x < 0 ? 0 : (x > ref - 1 ? ref - 1 : x);
    return ref > 1 ? c / (float)(ref - 1) : 0.0f;
}

static void testMouse(void) {
    static const int refs[] = { 2, 3, 100, 720, 1080, 1920, 2560, 3840, 7680, 32767 };
    unsigned r;
    int x;

    // 退化的參考尺寸
    CHECK(sgAbsToFraction(5, 0) == 0.0f);
    CHECK(sgAbsToFraction(5, 1) == 0.0f);
    CHECK(sgAbsToFraction(5, -3) == 0.0f);
    CHECK(sgAbsFromFraction(0.5f, 1) == 0);
    CHECK(sgAbsFromFraction(0.5f, 0) == 0);
    CHECK(sgAbsMove(0.5f, 10, 1) == 0);
    CHECK(sgAbsMove(0.5f, -10, 0) == 0);

    for (r = 0; r < sizeof(refs) / sizeof(refs[0]); r++) {
        const int ref = refs[r];
        int bad = 0;

        // 每一個座標：存入再還原要回到原位（不漂移）
        for (x = 0; x < ref; x++) {
            if (sgAbsFromFraction(sgAbsToFraction(x, ref), ref) != x) {
                bad++;
            }
        }
        CHECK(bad == 0);

        // 範圍外的座標夾到邊
        CHECK(sgAbsFromFraction(sgAbsToFraction(-5, ref), ref) == 0);
        CHECK(sgAbsFromFraction(sgAbsToFraction(ref + 5, ref), ref) == ref - 1);

        // 貼右緣之後往回移 1 格：要離得開
        {
            float f = sgAbsToFraction(ref - 1, ref);
            int pos = sgAbsMove(f, -1, ref);
            CHECK(pos == ref - 2 || ref == 2);
            if (ref == 2) {
                CHECK(pos == 0);
            }
            // 再往右推超過邊界：停在最後一格，不會是 ref
            CHECK(sgAbsMove(f, 1, ref) == ref - 1);
            CHECK(sgAbsMove(f, 30000, ref) == ref - 1);
        }
        // 貼左緣
        CHECK(sgAbsMove(sgAbsToFraction(0, ref), -1, ref) == 0);
        CHECK(sgAbsMove(sgAbsToFraction(0, ref), 1, ref) == 1);

        // 從右緣連續往左每次 1 格，走 ref-1 步要到 0（每一步都剛好 1 格）
        {
            float f = sgAbsToFraction(ref - 1, ref);
            int steps, pos = ref - 1, exact = 1;
            for (steps = 0; steps < ref - 1; steps++) {
                int next = sgAbsMove(f, -1, ref);
                if (next != pos - 1) {
                    exact = 0;
                }
                pos = next;
                f = sgAbsToFraction(pos, ref);
            }
            CHECK(exact);
            CHECK(pos == 0);
        }
    }

    // 確認這個測試抓得到原本的問題：舊算法在 1920 寬貼右緣、每次往左 1 格，永遠停在 1919
    {
        float f = oldStore(1919, 1920);
        int i, pos = 1919;
        for (i = 0; i < 50; i++) {
            pos = oldMove(f, -1, 1920);
            f = oldStore(pos, 1920);
        }
        CHECK(pos == 1919);
    }
}

// ── 時間軸模型 ──
// 一場平面多連線（兩條連線、沒有 QUIC），控制連線在 t=0 進入重連（peer 已銷毀）。
// 每 1 ms 一步：
//   連線通的時候，每 100 ms 收一次 PONG、每 8 ms 收一個影像封包；
//   [downFromMs, downToMs) 兩條連線都不通：PONG 與影像都沒有；
//   pongOnlyDown：這段期間只有 PONG 掉，影像照到；
//   影像接收端每 100 ms 要一次 IDR（最壞情況：每一次都送不出去，因為控制連線還沒連回來）；
//   控制連線在 reconnectAtMs 連回來（-1＝一直連不回來）。
// 回傳結束場次的時刻（毫秒），沒有結束回 -1。useNewRules＝0 時用改動前的規則（存活只看 PONG、重連中照樣結束）；
// 1＝§CTRL-ALIVE-VIDEO（影像算活著、不設上限）；2＝再加 §CTRL-LINKS-STALE（每一條 15 秒沒有 PONG 時影像不再算數）。
typedef struct {
    int downFromMs, downToMs;
    int pongOnlyDown;
    int reconnectAtMs;
    int runMs;
    int useNewRules;
} SCEN;

static int runScenario(const SCEN* s, const char** why) {
    uint32_t lastPongMs = 0, lastVideoMs = 0;
    uint64_t altDeadSinceMs = 0;
    int reconnecting = 1;
    int t;
    const uint64_t base = 100000;  // 起點不是 0（0 是「沒收過」）

    *why = "";
    for (t = 0; t < s->runMs; t++) {
        const uint64_t nowMs = base + (uint64_t)t;
        const int down = t >= s->downFromMs && t < s->downToMs;
        bool anyConfirmed, videoRecent, alive;

        if ((!down) && t % 100 == 0) {
            lastPongMs = sgStampMs(nowMs);
        }
        if ((!down || s->pongOnlyDown) && t % 8 == 0) {
            lastVideoMs = sgStampMs(nowMs);
        }
        if (reconnecting && s->reconnectAtMs >= 0 && t >= s->reconnectAtMs && !down) {
            reconnecting = 0;
        }

        // vrmlAnyAlive()：最近 1 秒內收過 PONG
        anyConfirmed = sgVideoRecent(lastPongMs, (uint32_t)nowMs, 1000);
        videoRecent = s->useNewRules && sgVideoRecent(lastVideoMs, (uint32_t)nowMs, SG_VIDEO_ALIVE_MS);
        {
            // vrmlLinksQuietMs()：最近一次 PONG 距今多久；沒收過 -1
            const int quiet = lastPongMs == 0 ? -1 : (int)((uint32_t)nowMs - lastPongMs);
            alive = sgLinksAlive(true, 2, anyConfirmed, videoRecent, s->useNewRules >= 2 ? quiet : -1);
        }

        // (3) 重連迴圈：每圈看一次（模型裡每 100 ms），別的傳輸連續 2 秒不通就結束
        if (reconnecting && t % 100 == 0) {
            if (!alive) {
                if (altDeadSinceMs == 0) {
                    altDeadSinceMs = nowMs;
                }
                if (nowMs - altDeadSinceMs >= 2000) {
                    *why = "reconnect loop: no transport for 2 s";
                    return t;
                }
            }
            else {
                altDeadSinceMs = 0;
            }
        }

        // (2) IDR 請求：控制連線沒連回來就送不出去
        if (reconnecting && t % 100 == 50) {
            const uint32_t videoAgeMs = sgAgeMs(lastVideoMs, (uint32_t)nowMs);
            const uint32_t quietMs = s->useNewRules
                    ? sgCtrlQuietMs(videoAgeMs, lastPongMs == 0 ? -1 : (int)((uint32_t)nowMs - lastPongMs))
                    : UINT32_MAX;
            const int action = sgCtrlSendFailAction(false, alive, s->useNewRules ? reconnecting != 0 : false,
                                                    quietMs);
            if (action == SG_SENDFAIL_TERMINATE) {
                *why = "IDR request could not be sent";
                return t;
            }
        }
    }
    return -1;
}

static void testTimeline(void) {
    const char* why;
    int end;

    // A. 兩條同斷 1.5 秒（1000～2500 ms），控制連線 3 秒時連回來：不可結束
    {
        SCEN s = { 1000, 2500, 0, 3000, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  A new: both links down 1.5 s            -> %s%s\n", end < 0 ? "session survives" : "TERMINATED: ", end < 0 ? "" : why);
        CHECK(end < 0);
        // 改動前同一個情境會結束（確認模型抓得到原本的問題）
        s.useNewRules = 0;
        end = runScenario(&s, &why);
        printf("  A old: both links down 1.5 s            -> %s (t=%d ms, %s)\n", end < 0 ? "session survives" : "terminated", end, why);
        CHECK(end >= 0 && end < 2500);
        CHECK(strcmp(why, "IDR request could not be sent") == 0);
    }
    // B. 真的全斷（1000 ms 之後再也沒有封包）：要結束，而且在斷線後 4 秒內
    {
        SCEN s = { 1000, 1000000, 0, -1, 20000, 1 };
        end = runScenario(&s, &why);
        printf("  B new: everything down for good         -> terminated at t=%d ms (%s)\n", end, why);
        CHECK(end >= 1000 + 2000);       // 至少撐過「PONG 逾時」的 1 秒
        CHECK(end <= 1000 + 4000);       // 1 秒判定不通＋2 秒收尾，加上輪詢的零頭
        CHECK(strcmp(why, "reconnect loop: no transport for 2 s") == 0);
    }
    // C. 只有 PONG 掉了 5 秒，影像照到，控制連線一直連不回來：不可結束（存活加計影像）
    {
        SCEN s = { 1000, 6000, 1, -1, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  C new: PONGs lost 5 s, video still flows -> %s%s\n", end < 0 ? "session survives" : "TERMINATED: ", end < 0 ? "" : why);
        CHECK(end < 0);
        s.useNewRules = 0;
        end = runScenario(&s, &why);
        CHECK(end >= 0);
    }
    // D. 兩條同斷 2.5 秒：模型上還撐得住（1 秒判定＋2 秒收尾），3.5 秒就要結束
    {
        SCEN s = { 1000, 3500, 0, 5000, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  D new: both links down 2.5 s            -> %s\n", end < 0 ? "session survives" : "terminated");
        CHECK(end < 0);
        s.downToMs = 4500;
        end = runScenario(&s, &why);
        printf("  D new: both links down 3.5 s            -> %s (t=%d ms)\n", end < 0 ? "session survives" : "terminated", end);
        CHECK(end >= 0);
    }
    // E. 沒有任何中斷：不結束
    {
        SCEN s = { 0, 0, 0, 500, 10000, 1 };
        end = runScenario(&s, &why);
        CHECK(end < 0);
    }
    // F. 2.0.441 B6s：host 已結束場次，PONG 再也不來，host 出口佇列裡的舊影像封包一直滴、控制連線連不回來。
    //    §CTRL-LINKS-STALE 之前永遠不結束（模型裡影像不斷）；之後在 PONG 停了 15 秒＋2 秒收尾時結束
    {
        SCEN s = { 1000, 1000000, 1, -1, 40000, 2 };
        end = runScenario(&s, &why);
        printf("  F new: PONGs gone for good, stale video   -> %s (t=%d ms, %s)\n", end < 0 ? "session survives" : "terminated", end, why);
        CHECK(end >= 1000 + (int)SG_LINKS_VIDEO_ONLY_MAX_MS + 1900);
        CHECK(end <= 1000 + (int)SG_LINKS_VIDEO_ONLY_MAX_MS + 2200);
        s.useNewRules = 1;
        end = runScenario(&s, &why);
        CHECK(end < 0);
        // C 情境（PONG 只掉 5 秒）在新規則下仍然撐得住
        {
            SCEN c = { 1000, 6000, 1, -1, 30000, 2 };
            end = runScenario(&c, &why);
            CHECK(end < 0);
        }
        // A、B 在新規則下結果不變
        {
            SCEN a = { 1000, 2500, 0, 3000, 10000, 2 };
            SCEN b = { 1000, 1000000, 0, -1, 20000, 2 };
            CHECK(runScenario(&a, &why) < 0);
            end = runScenario(&b, &why);
            CHECK(end >= 3000 && end <= 5000);
        }
    }
}

// ── §FEC-STATUS-FAST ──
static void testFecFast(void) {
    SG_FECFAST s;
    int waitMs = 0;
    uint32_t n;
    int i;

    // 啟用條件：外地的 VR 場次才開
    CHECK(sgFecFastSession(true, true));
    CHECK(!sgFecFastSession(true, false));   // 區網的 VR
    CHECK(!sgFecFastSession(false, true));   // 外地的平面場次
    CHECK(!sgFecFastSession(false, false));

    // 哪一份狀態算「收不齊」
    CHECK(sgFecStatusShort(40, 20, 3));      // 收到 23 個，要 40 個
    CHECK(sgFecStatusShort(40, 0, 0));       // 整幀沒到時合成的那一份
    CHECK(!sgFecStatusShort(40, 36, 4));     // 剛好夠：靠 FEC 還原了
    CHECK(!sgFecStatusShort(40, 40, 0));
    CHECK(!sgFecStatusShort(0, 0, 0));       // 還沒有任何一幀的資料
    CHECK(sgFecStatusShort(1, 0, 0));
    CHECK(!sgFecStatusShort(40, 39, 0xFFFF)); // 欄位亂掉也不會溢位成「不夠」

    // 沒有登記：不送、不要求醒來
    sgFecFastReset(&s);
    n = sgFecFastBudget(&s, false, 1000, &waitMs);
    CHECK(n == 0 && waitMs == -1);

    // 第一次登記：馬上可以送，一次最多一整批
    n = sgFecFastBudget(&s, true, 1000, &waitMs);
    CHECK(n == SG_FECFAST_BURST && waitMs == -1);
    sgFecFastSpent(&s, 1);

    // 最小間隔比最短的幀週期（144 Hz）短：每一幀的回報都不必等上一幀的
    CHECK(SG_FECFAST_MIN_GAP_MS * 144u < 1000u);
    // 2 ms 後又一份（同一幀的下一個 FEC block）：離上一次不到 5 ms，擋下，3 ms 後再來
    n = sgFecFastBudget(&s, true, 1002, &waitMs);
    CHECK(n == 0 && waitMs == 3);
    // 提早醒來（別的事叫醒）：還是擋，登記留著
    n = sgFecFastBudget(&s, false, 1004, &waitMs);
    CHECK(n == 0 && waitMs == 1);
    // 過了最小間隔：送。桶子＝8 − 1 份＋20 ms 補回的 1.6 份，夾在 8 份
    n = sgFecFastBudget(&s, false, 1020, &waitMs);
    CHECK(n == 8 && waitMs == -1);
    sgFecFastSpent(&s, 8);
    // 送完就沒有登記了
    n = sgFecFastBudget(&s, false, 1040, &waitMs);
    CHECK(n == 0 && waitMs == -1);

    // 桶子用完：1040 時有 20 ms × 8＝1.6 份 → 可以送 1 份
    n = sgFecFastBudget(&s, true, 1040, &waitMs);
    CHECK(n == 1 && waitMs == -1);
    sgFecFastSpent(&s, 1);
    // 1060：0.6＋1.6＝2.2 份 → 2 份
    n = sgFecFastBudget(&s, true, 1060, &waitMs);
    CHECK(n == 2);
    sgFecFastSpent(&s, 2);
    // 取了額度卻一份都沒送（佇列被 lossStats 先取走、或控制連線不通）：額度不扣
    n = sgFecFastBudget(&s, true, 1080, &waitMs);
    CHECK(n == 1);                            // 0.2＋1.6
    sgFecFastSpent(&s, 0);
    n = sgFecFastBudget(&s, true, 1100, &waitMs);
    CHECK(n == 3);                            // 1.8＋1.6
    sgFecFastSpent(&s, 3);

    // 桶子真的空了：回報「補到一份要多久」
    sgFecFastReset(&s);
    n = sgFecFastBudget(&s, true, 5000, &waitMs);
    sgFecFastSpent(&s, n);                    // 一次用完 8 份
    n = sgFecFastBudget(&s, true, 5020, &waitMs);
    CHECK(n == 1);                            // 20 ms 補 1.6 份
    sgFecFastSpent(&s, 1);                    // 剩 0.6 份
    n = sgFecFastBudget(&s, true, 5040, &waitMs);
    CHECK(n == 2);
    sgFecFastSpent(&s, 2);                    // 剩 0.2 份
    n = sgFecFastBudget(&s, true, 5060, &waitMs);
    CHECK(n == 1);
    sgFecFastSpent(&s, 1);                    // 剩 0.8 份
    n = sgFecFastBudget(&s, true, 5080, &waitMs);
    CHECK(n == 2);
    sgFecFastSpent(&s, 2);                    // 剩 0.4 份（credit 40）
    n = sgFecFastBudget(&s, true, 5100, &waitMs);
    CHECK(n == 2);
    sgFecFastSpent(&s, 2);                    // 剩 0
    // 這裡手動把最近一次送的時刻推遠，單看桶子：空的時候要等 13 ms（100÷8 無條件進位）
    s.lastMs = 0;
    s.sentOnce = false;
    n = sgFecFastBudget(&s, true, 5100, &waitMs);
    CHECK(n == 0 && waitMs == 13);
    n = sgFecFastBudget(&s, false, 5113, &waitMs);
    CHECK(n == 1 && waitMs == -1);

    // 長時間沒事之後桶子不會超過上限
    sgFecFastReset(&s);
    (void)sgFecFastBudget(&s, false, 100, &waitMs);
    n = sgFecFastBudget(&s, true, 100 + 3600000, &waitMs);
    CHECK(n == SG_FECFAST_BURST);

    // 時鐘倒退（不該發生）：不補、不當掉、不會卡住
    sgFecFastReset(&s);
    n = sgFecFastBudget(&s, true, 9000, &waitMs);
    sgFecFastSpent(&s, n);
    n = sgFecFastBudget(&s, true, 8000, &waitMs);
    CHECK(n == 0 && waitMs > 0 && waitMs <= 13);

    // 任何 100 ms 內提早送的份數不超過 2 批（一整桶＋這段時間補回來的）
    sgFecFastReset(&s);
    {
        uint32_t sentAt[400];
        uint32_t total = 0;
        int t;
        memset(sentAt, 0, sizeof(sentAt));
        for (t = 0; t < 400; t++) {
            n = sgFecFastBudget(&s, true, 20000 + (uint64_t)t, &waitMs);  // 每毫秒都有新的收不齊
            sgFecFastSpent(&s, n);
            sentAt[t] = n;
            total += n;
        }
        for (t = 0; t + 100 <= 400; t++) {
            uint32_t win = 0;
            for (i = 0; i < 100; i++) {
                win += sentAt[t + i];
            }
            CHECK(win <= 2 * SG_FECFAST_BURST);
        }
        // 400 ms：開場一桶 8 份＋之後每 100 ms 8 份
        CHECK(total >= 8 + 3 * 8 - 2 && total <= 8 + 4 * 8);
        printf("  fec-fast: a failed frame every ms for 400 ms -> %u early statuses (cap %u)\n", total, 8u + 4u * 8u);
    }
}

// 時間軸模型：外地線路的容量在 t＝0 掉下來，之後每一幀都收不齊（每幀一份 FEC 狀態，在下一幀開始到的時候產生）。
// 比「host 拿到第 k 張收不齊的幀的回報」的時刻（只算 client 這一段，不含上行延遲）。
//   舊：lossStats 每 100 ms 取一次佇列（phaseMs＝第一張收不齊的幀落在這 100 ms 的哪裡），佇列最多 8 份，滿了丟新的
//   新：照 sgFecFastBudget；桶子沒額度的那幾份仍由 lossStats 的那一批帶走
// 回傳第 k 份離開 client 的時刻（ms，相對 t＝0）；-1＝那一份被丟掉。
static int fecReportLeaveMs(int fps, int k, int phaseMs, int fast) {
    SG_FECFAST s;
    int queued[64];      // 佇列裡的份（存第幾張）
    int nq = 0;
    int produced = 0;
    int t;
    int waitMs;

    sgFecFastReset(&s);
    for (t = 0; t < 1000; t++) {
        bool request = false;
        int i;
        // 第 j 張（從 1 起算）在 j × 幀週期 的時刻產生狀態
        while ((produced + 1) * 1000 / fps <= t) {
            produced++;
            if (nq < 8) {
                queued[nq++] = produced;
            }
            else if (produced == k) {
                return -1;
            }
            request = true;
        }
        if (fast) {
            uint32_t n = sgFecFastBudget(&s, request, 100000 + (uint64_t)t, &waitMs);
            uint32_t sent = 0;
            while (sent < n && nq > 0) {
                if (queued[0] == k) {
                    return t;
                }
                for (i = 1; i < nq; i++) {
                    queued[i - 1] = queued[i];
                }
                nq--;
                sent++;
            }
            if (n > 0) {
                sgFecFastSpent(&s, sent);
            }
        }
        if (t % 100 == phaseMs % 100) {
            for (i = 0; i < nq; i++) {
                if (queued[i] == k) {
                    return t;
                }
            }
            nq = 0;
        }
    }
    return -1;
}

static void testFecFastTimeline(void) {
    static const int fpsList[3] = { 72, 90, 120 };
    int f;

    for (f = 0; f < 3; f++) {
        const int fps = fpsList[f];
        int k;
        for (k = 1; k <= 4; k += 3) {
            int phase;
            int oldSum = 0, oldMax = 0, newSum = 0, newMax = 0;
            for (phase = 0; phase < 100; phase++) {
                const int o = fecReportLeaveMs(fps, k, phase, 0);
                const int n = fecReportLeaveMs(fps, k, phase, 1);
                const int made = k * 1000 / fps;
                CHECK(o >= 0 && n >= 0);
                CHECK(n <= o);                                   // 不會比原本晚
                CHECK(n - made <= (int)SG_FECFAST_MIN_GAP_MS);   // 產生之後最多等一個最小間隔
                oldSum += o - made;
                newSum += n - made;
                if (o - made > oldMax) oldMax = o - made;
                if (n - made > newMax) newMax = n - made;
            }
            printf("  fec-fast: %3d fps, failed frame #%d waits in the client: old avg %2d ms (max %2d), new avg %2d ms (max %2d)\n",
                   fps, k, oldSum / 100, oldMax, newSum / 100, newMax);
            CHECK(oldMax >= 90);
            CHECK(newSum < oldSum);
        }
    }
    // 沒有登記（區網、或沒有收不齊的幀）時 sgFecFastBudget 從不回傳額度：送出的時刻完全由 lossStats 決定
    {
        SG_FECFAST s;
        int waitMs;
        int t;
        sgFecFastReset(&s);
        for (t = 0; t < 1000; t++) {
            CHECK(sgFecFastBudget(&s, false, 50000 + (uint64_t)t, &waitMs) == 0 && waitMs == -1);
        }
    }
}

// ── §FLAT-SPEC-LOSS ──
static void testFlatSpecLoss(void) {
    int m;
    // 16 種組合只有一種是 true
    for (m = 0; m < 16; m++) {
        const bool multiLink = (m & 1) != 0, vr = (m & 2) != 0, repair = (m & 4) != 0, dual = (m & 8) != 0;
        CHECK(sgFlatSpecLoss(multiLink, vr, repair, dual) == (m == 1));
    }
}

// ── §CTRL-BYE（第二條路）──
static void testCtrlByeFallback(void) {
    // 非主動停止（連線途中失敗清理）：任何狀態都不送替代通道
    CHECK(sgCtrlByeFallback(false, true, true, false, true, false, true) == SG_CTRL_BYE_NONE);
    CHECK(sgCtrlByeFallback(false, true, true, false, false, false, true) == SG_CTRL_BYE_NONE);
    // 尚未開流：不送替代通道
    CHECK(sgCtrlByeFallback(true, false, true, false, true, false, true) == SG_CTRL_BYE_NONE);
    CHECK(sgCtrlByeFallback(true, false, true, false, false, false, true) == SG_CTRL_BYE_NONE);
    // ENet 正常連線中且沒被 QUIC bypass：交給既有的 ENet disconnect data
    CHECK(sgCtrlByeFallback(true, true, true, true, true, false, true) == SG_CTRL_BYE_NONE);
    CHECK(sgCtrlByeFallback(true, true, true, true, false, false, true) == SG_CTRL_BYE_NONE);
    // ENet 斷線＋QUIC 可用＋加密控制串流：走 QUIC（即使多連線也活著，優先 QUIC）
    CHECK(sgCtrlByeFallback(true, true, true, false, true, false, false) == SG_CTRL_BYE_QUIC);
    CHECK(sgCtrlByeFallback(true, true, true, false, true, false, true) == SG_CTRL_BYE_QUIC);
    // ENet 看起來連著但 QUIC failover 已繞過 ENet：走 QUIC
    CHECK(sgCtrlByeFallback(true, true, true, true, true, true, false) == SG_CTRL_BYE_QUIC);
    // ENet 斷線＋QUIC 可用但未加密控制串流：不可走 QUIC（沒多連線就放棄，有多連線就改走多連線）
    CHECK(sgCtrlByeFallback(true, true, false, false, true, false, false) == SG_CTRL_BYE_NONE);
    CHECK(sgCtrlByeFallback(true, true, false, false, true, false, true) == SG_CTRL_BYE_MLINK);
    // ENet 斷線＋沒有 QUIC＋多連線活著：走多連線
    CHECK(sgCtrlByeFallback(true, true, true, false, false, false, true) == SG_CTRL_BYE_MLINK);
    CHECK(sgCtrlByeFallback(true, true, false, false, false, false, true) == SG_CTRL_BYE_MLINK);
    // ENet 斷線＋沒有 QUIC＋沒有多連線（平面單連線或全斷）：送不到
    CHECK(sgCtrlByeFallback(true, true, true, false, false, false, false) == SG_CTRL_BYE_NONE);
    CHECK(sgCtrlByeFallback(true, true, true, true, false, true, false) == SG_CTRL_BYE_NONE);
}

// ── §RTP-PEER-GATE ──
static void testPeerGate(void) {
    SG_PEER_GATE g;
    uint64_t t = 5000000;
    int i;

    memset(&g, 0, sizeof(g));
    CHECK(sgPeerGateUnknown(&g, t));             // 還沒收過 host 的：照收（主機從別張網卡回的也收得到）
    sgPeerGateKnown(&g);
    CHECK(!sgPeerGateUnknown(&g, t));            // 收過之後，陌生的丟掉
    for (i = 0; i < 100; i++) {                  // host 的一直來：陌生的一直丟，多久都一樣
        t += 100000;
        sgPeerGateKnown(&g);
        CHECK(!sgPeerGateUnknown(&g, t));
        CHECK(!sgPeerGateUnknown(&g, t + 50000));
    }
    t += 50000;
    CHECK(!sgPeerGateUnknown(&g, t + SG_PEER_GATE_HOLD_US - 50001));
    CHECK(g.dropped == 202);
    // host 換了位址：從最後一次確認算起滿 1 秒就認新的，不再丟
    CHECK(sgPeerGateUnknown(&g, t + SG_PEER_GATE_HOLD_US));
    CHECK(sgPeerGateUnknown(&g, t + SG_PEER_GATE_HOLD_US + 1));
    CHECK(sgPeerGateUnknown(&g, t + 60000000));
    // 原本的位址又有封包：重新以它為準
    sgPeerGateKnown(&g);
    CHECK(!sgPeerGateUnknown(&g, t + 60000001));
    CHECK(g.dropped == 203);
}

// ── §RTP-FRAME-JUMP（接上真佇列的情境在 test_frame_jump.c）──
static void testFrameJump(void) {
    SG_FRAME_JUMP g;
    uint64_t t = 9000000;
    int i;

    memset(&g, 0, sizeof(g));
    CHECK(sgFrameJumpOk(&g, 5000, 60, t));       // 第一個：以它為準
    CHECK(!sgFrameJumpOk(&g, 5065, 60, t));      // 額度 64 幀
    CHECK(sgFrameJumpOk(&g, 5064, 60, t));
    CHECK(!sgFrameJumpOk(&g, 5065, 60, t));      // 用完了
    CHECK(sgFrameJumpOk(&g, 5064, 60, t));       // 同一幀的其他封包不扣
    CHECK(sgFrameJumpOk(&g, 4000, 60, t));       // 落後的交給佇列決定
    CHECK(!sgFrameJumpOk(&g, 5064u + 0x80000000u, 60, t));  // 剛好差半圈：不當成落後
    CHECK(g.rejected == 3);
    t += 8334;                                   // 每秒補兩倍幀率：60 fps 時 8.3 ms 一幀
    CHECK(sgFrameJumpOk(&g, 5065, 60, t));

    // 幀號繞回 0
    g.valid = false;
    CHECK(sgFrameJumpOk(&g, 0xFFFFFFFEu, 60, t));
    CHECK(sgFrameJumpOk(&g, 0xFFFFFFFFu, 60, t));
    CHECK(sgFrameJumpOk(&g, 0, 60, t));
    CHECK(g.head == 0);

    // 只有超過額度的封包、連續 300 ms 沒有別的：真的跳了
    CHECK(!sgFrameJumpOk(&g, 9000, 60, t));
    CHECK(!sgFrameJumpOk(&g, 9001, 60, t + SG_JUMP_CONFIRM_US - 1));
    CHECK(sgFrameJumpOk(&g, 9002, 60, t + SG_JUMP_CONFIRM_US));
    CHECK(g.head == 9002);
    // 中間只要有接近的，就不成立
    t += 1000000;
    CHECK(sgFrameJumpOk(&g, 9003, 60, t));
    g.looseUntilUs = 0;
    g.credit = 0;
    for (i = 0; i < 50; i++) {
        CHECK(!sgFrameJumpOk(&g, 90000, 60, t + 1000));
        t += 16667;
        CHECK(sgFrameJumpOk(&g, 9004u + (uint32_t)i, 60, t));
    }
    CHECK(g.credit <= 64ull * 1000000u);         // 沒斷過的時候額度封頂

    // 斷線補的額度不會一次一次累積
    for (i = 0; i < 100; i++) {
        t += 600000;
        CHECK(sgFrameJumpOk(&g, 9054u + (uint32_t)i, 60, t));
    }
    CHECK(g.credit <= (64ull + 72ull) * 1000000u);
}

int main(void) {
    testVideoRecent();
    testLinksAlive();
    testCtrlEnetStale();
    testCtrlHostGone();
    testRecoveryRttMin();
    testSendFail();
    testFirstFrame();
    testFirstFrameTimeline();
    testSendFailGraceTimeline();
    testMouse();
    testFecFast();
    testFecFastTimeline();
    testFlatSpecLoss();
    testCtrlByeFallback();
    testPeerGate();
    testFrameJump();
    printf("timeline model:\n");
    testTimeline();
    testCtrlHostGoneTimeline();
    testFlatCtrlGrace();
    printf("%s: %d checks, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
