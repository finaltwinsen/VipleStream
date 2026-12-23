// VipleStream：場次存活與輸入座標的幾個小判斷，寫成不碰全域狀態的 inline 函式，
// 讓 ControlStream.c／VideoStream.c／InputStream.c 與離線測試（tests/stream_guards/）用同一份。
//
//   §CTRL-ALIVE-VIDEO     多連線的存活判斷加計「最近收到影像封包」（§CTRL-LINKS-STALE：PONG 斷太久就不算）
//   §CTRL-STALE-ENET      控制連線只靠遲到的舊 ACK 撐著：主動重連
//   §CTRL-HOST-GONE       host 在 PONG 說控制連線已經不在：主動重連
//   §CTRL-FLAT-GRACE      沒有多連線的 2D 場次：控制連線斷掉時先試著重連，不要立刻結束整場
//   §RTT-LINK-MIN         2D 復原用的 RTT 取 ENet 與多連線 PONG 較小者
//   §CTRL-RECONNECT-DROP  控制連線重連期間，送不出去的 IDR／RFI／LTR ACK 丟掉，不結束整場
//   §CTRL-SENDFAIL-GRACE  兩條連線同時短暫不通（控制連線還沒逾時）時，一次送不出去也不結束整場
//   §FIRST-FRAME-STALL    第一張完整畫面之前影像就停住：逾時結束
//   §MOUSE-ABS-EDGE       LiSendMouseMoveAsMousePositionEvent 的存入與還原用同一個寬
//   §FEC-STATUS-FAST      外地的 VR 場次：收不齊的幀，FEC 狀態不等 100 ms 的批次、馬上送（有限速）
//   §FLAT-SPEC-LOSS       2D 多連線場次沒有東西可等時，恢復「提早判定這一幀救不回」
//   §CTRL-BYE             結束串流時 ENet 不可用：決定要不要從 QUIC 或多連線送出正常離開訊息
//   §RTP-PEER-GATE        影音封包的來源不是 host：丟掉（host 自己換位址時最多 1 秒就認回來）
//   §RTP-FRAME-JUMP       幀號往前跳得比時間還快：不採納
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

// §CTRL-LINKS-STALE（2026-12-06）：只靠「最近收過影像封包」撐著的上限。每一條連線都這麼久沒有 PONG（host 完全沒有回應）時，
// 還在到的影像多半是 host 出口佇列裡的舊封包（2.0.441 實測：host 出口限速 0.1 Mbps、host 已結束場次，舊封包又滴了 50 秒），
// 不再當成活著。PONG 掉一兩秒（§CTRL-ALIVE-VIDEO 要處理的情況）遠短於這個值。
#define SG_LINKS_VIDEO_ONLY_MAX_MS 15000u

// 多連線「還活著」：這一場有開多連線、有連線，而且（有一條最近收過 PONG，或最近收過影像封包）。
// 只看 PONG 時，PONG 連掉幾個（1 秒）就被當成全斷，影像其實還在到。
// pongQuietMs：所有連線裡最近一次 PONG 距今多久（vrmlLinksQuietMs；-1＝沒有連線收過 PONG，不設上限）。
// 達到 SG_LINKS_VIDEO_ONLY_MAX_MS 時影像封包不再算數（§CTRL-LINKS-STALE）。
static inline bool sgLinksAlive(bool multilinkSession, int linkCount, bool anyConfirmed, bool videoRecent,
                                int pongQuietMs) {
    if (!multilinkSession || linkCount <= 0) {
        return false;
    }
    if (anyConfirmed) {
        return true;
    }
    return videoRecent && (pongQuietMs < 0 || (uint32_t)pongQuietMs < SG_LINKS_VIDEO_ONLY_MAX_MS);
}

// §CTRL-STALE-ENET（2026-12-06）：控制連線（ENet）看起來還連著，其實只是被 host 出口佇列裡遲到的舊 ACK 撐著——ENet 收到任何 ACK
// 都會把逾時重新起算，舊 ACK 每幾秒滴一個，10 秒逾時就永遠不會到（2.0.441 實測 host 已結束場次，client 卡 40 秒才發現）。
// 條件：多連線場次、沒有 QUIC、每一條連線都 SG_CTRL_STALE_PONG_MS 以上沒有 PONG、ENet 的平滑 RTT 已經膨脹到
// SG_CTRL_STALE_ENET_RTT_MS 以上。成立就主動走既有的控制連線重連（host 還在就重連成功；不在的話重連迴圈依存活判斷結束場次）。
// 只有 PONG 斷、ENet 正常（RTT 小）時不動。
#define SG_CTRL_STALE_PONG_MS     12000u
#define SG_CTRL_STALE_ENET_RTT_MS 5000u

static inline bool sgCtrlEnetStale(bool multilinkSession, bool quicAlive, int pongQuietMs, bool enetRttValid,
                                   uint32_t enetRttMs) {
    return multilinkSession && !quicAlive && pongQuietMs >= 0 && (uint32_t)pongQuietMs >= SG_CTRL_STALE_PONG_MS &&
           enetRttValid && enetRttMs >= SG_CTRL_STALE_ENET_RTT_MS;
}

// §CTRL-LAG-ENET（2026-12-06，2.0.442 實機 B6s）：連線的 PONG 都正常、ENet 的 RTT 卻停在幾十秒＝host 已經把這條控制連線
// 丟掉（host 印 control ping timeout suppressed），client 的 ENet 只被遲到的舊 ACK 撐著、遲遲不判逾時，控制連線 37 秒不通。
// 這個樣子持續 SG_CTRL_LAG_HOLD_MS 就主動重連（連線活著，host 的 §CTRL-TAKEOVER 會讓新連線接手）。
// §CTRL-LAG-ACK（2026-12-06，2.0.445 實機 drop1／drop2）：ENet 的 RTT 只在收到 ACK 時更新。host 丟掉控制連線之後，限速解除時
// 連線的 PONG 馬上回來，ENet 卻 10 秒左右一個 ACK 都收不到，RTT 就凍在限速中的 3672／2149 ms、到不了 5 秒；之後遲到的舊 ACK
// 才把它推上去，8 秒的計時從那時才起算，控制連線因此 21～24 秒才重連。所以「ENet 已經 SG_CTRL_LAG_ACK_QUIET_MS 沒收到 ACK」
// 也算膨脹（正常時 ENet 每 500 ms 沒收到東西就送 ping，連線有回應時 ACK 不會停這麼久）。
// enetAckQuietMs：ENet 最近一次收到 ACK 距今多久（-1＝這條連線還沒收過）。
#define SG_CTRL_LAG_PONG_MS      2000u
#define SG_CTRL_LAG_HOLD_MS      8000u
#define SG_CTRL_LAG_ACK_QUIET_MS 3000u
static inline bool sgCtrlEnetLagging(bool multilinkSession, bool quicAlive, int pongQuietMs, bool enetRttValid,
                                     uint32_t enetRttMs, int enetAckQuietMs) {
    return multilinkSession && !quicAlive && pongQuietMs >= 0 && (uint32_t)pongQuietMs < SG_CTRL_LAG_PONG_MS &&
           enetRttValid &&
           (enetRttMs >= SG_CTRL_STALE_ENET_RTT_MS ||
            (enetAckQuietMs >= 0 && (uint32_t)enetAckQuietMs >= SG_CTRL_LAG_ACK_QUIET_MS));
}

// §CTRL-HOST-GONE（2026-12-06，2.0.446 實機）：host 出口長時間阻塞解除後，host 早就丟掉控制連線，client 的 ENet 卻被
// 出口佇列裡遲到的舊封包一直刷新 lastReceiveTime 與 RTT（§CTRL-LAG-ACK 實測「last ACK 0～31 ms ago」從沒觸發），
// 控制連線 19～23 秒才重連。改看 host 明講的：新 host 在控制連線不在時，每個 PONG 附 VIPLE_VR_LINK_PONG_F_CTRL_GONE。
// 只算往返 < SG_CTRL_GONE_PONG_RTT_MS 的 PONG（排在出口佇列裡的舊 PONG 往返是好幾秒——阻塞還沒解除時不動，
// 免得重連在阻塞中失敗、退避把恢復拖得更久）；任一條連線從第一個這樣的 PONG 起連續 SG_CTRL_GONE_HOLD_MS 都帶旗標
// （最近 SG_CTRL_GONE_FRESH_MS 內還收得到）就重連，兩次之間至少 SG_CTRL_GONE_MIN_GAP_MS。
// 收到沒帶旗標的 PONG 就歸零；控制連線重連後，重連之前送出的 PING 換回來的 PONG 一律不看（PONG 帶回 client 的送出時刻）。
// 舊 host 從不帶旗標：這條規則永遠不成立，其餘行為不變。
#define SG_CTRL_GONE_HOLD_MS      1000u
#define SG_CTRL_GONE_PONG_RTT_MS  1000u
#define SG_CTRL_GONE_FRESH_MS     750u
#define SG_CTRL_GONE_MIN_GAP_MS   5000u

typedef struct {
    uint64_t sinceMs;  // 這一串帶旗標的 PONG 第一個收到的時刻（0＝沒有）
    uint64_t lastMs;   // 最近一個帶旗標的 PONG 收到的時刻
} SG_CTRL_GONE;

static inline void sgCtrlGoneReset(SG_CTRL_GONE* s) {
    s->sinceMs = 0;
    s->lastMs = 0;
}

// PING 的送出時刻（client 微秒時戳的低 32 位元，PONG 原樣帶回）是不是在 epochUs 當下或之後。差值以有號 32 位元看（±35 分鐘內有效）
static inline bool sgUs32AtOrAfter(uint32_t sentUs, uint32_t epochUs) {
    return (int32_t)(sentUs - epochUs) >= 0;
}

// 收到一個 PONG。flagged：帶 CTRL_GONE；rttUs：這個 PONG 量到的往返；beforeEpoch：它回的是控制連線重連之前送出的 PING
static inline void sgCtrlGoneOnPong(SG_CTRL_GONE* s, bool flagged, uint32_t rttUs, bool beforeEpoch, uint64_t nowMs) {
    if (beforeEpoch) {
        return;
    }
    if (!flagged) {
        sgCtrlGoneReset(s);
        return;
    }
    if (rttUs >= SG_CTRL_GONE_PONG_RTT_MS * 1000u) {
        return;  // 出口佇列裡的舊 PONG：既不開始也不打斷
    }
    if (s->sinceMs == 0) {
        s->sinceMs = nowMs != 0 ? nowMs : 1;
    }
    s->lastMs = nowMs;
}

// 旗標已經連續多久（毫秒，封頂 60000）；這一條現在沒在說（沒有、或最近 SG_CTRL_GONE_FRESH_MS 沒收到）回 -1
static inline int sgCtrlGoneHeldMs(const SG_CTRL_GONE* s, uint64_t nowMs) {
    uint64_t held;
    if (s->sinceMs == 0 || nowMs < s->lastMs || nowMs - s->lastMs > SG_CTRL_GONE_FRESH_MS) {
        return -1;
    }
    held = nowMs >= s->sinceMs ? nowMs - s->sinceMs : 0;
    return held > 60000 ? 60000 : (int)held;
}

// 要不要因此重連。heldMs：各條連線 sgCtrlGoneHeldMs 的最大值；lastTriggerMs：上一次因此重連（0＝還沒有）
static inline bool sgCtrlHostGone(bool multilinkSession, int heldMs, uint64_t nowMs, uint64_t lastTriggerMs) {
    return multilinkSession && heldMs >= 0 && (uint32_t)heldMs >= SG_CTRL_GONE_HOLD_MS &&
           (lastTriggerMs == 0 || nowMs < lastTriggerMs || nowMs - lastTriggerMs >= SG_CTRL_GONE_MIN_GAP_MS);
}

// §CTRL-FLAT-GRACE（2026-12-13）：沒有多連線、沒有 QUIC 的 2D 場次（單一路徑）在控制連線斷掉時，不要立刻結束整場。
// host 出口阻塞 5～7 秒時，client 的 ENet 可能先逾時（10 秒），但影像其實還在到、host 也還在收 client 的影像 UDP PING；
// 多連線場次有 §CTRL-PING-GRACE 與 §VR-LINK-GRACE 撐住，單一路徑以前直接 connectionTerminated。
// 這裡用既有的 ENet 重連迴圈試 SG_FLAT_CTRL_GRACE_MS（host 還在就會用同一組 connect data 接手）；
// 真的斷線（host 不在）就在這段時間內重連失敗、照原本的錯誤結束。VR 或平面多連線場次仍走 altTransportAlive 的
// 「連續 2 秒沒有其他傳輸才結束」，行為不變。
#define SG_FLAT_CTRL_GRACE_MS 10000u
// 單一路徑寬限期間，影像也連續這麼久沒有進來就結束。ENet 的逾時是 10 秒：host 出口阻塞 5～7 秒時，
// 阻塞解除後影像至少已經回來約 3 秒（10 秒減 7 秒），影像年齡遠小於這個值；真的斷線（影像與控制都不通）
// 則在 ENet 逾時當下影像年齡已經 10 秒，直接結束，不必多等。
#define SG_FLAT_CTRL_NO_VIDEO_MS 4000u
// 「最近收過影像」的判定窗（和 §CTRL-ALIVE-VIDEO 同一個值）
#define SG_FLAT_CTRL_VIDEO_ALIVE_MS 1000u

// 這個場次是不是單一路徑的 2D：沒有 VR、沒有多連線、也沒有 QUIC 可當控制通道
static inline bool sgFlatCtrlSession(bool vrSession, bool multilinkSession, bool quicAvailable) {
    return !vrSession && !multilinkSession && !quicAvailable;
}

// sgStampMs 記下的時刻距離 now 多久（毫秒）。last 為 0＝還沒收過（回 UINT32_MAX）；
// 另一條執行緒剛寫入、比 now 新時當成剛收到（回 0），避免無號減法變成天文數字。
static inline uint32_t sgAgeMs(uint32_t lastMs, uint32_t nowMs) {
    uint32_t age;
    if (lastMs == 0) {
        return UINT32_MAX;
    }
    age = nowMs - lastMs;
    return age >= 0x80000000u ? 0 : age;
}

// 重連迴圈這一圈要不要結束場次。
// flatGrace＝單一路徑寬限（sgFlatCtrlSession 成立）；downSinceMs＝控制連線斷掉的時刻；
// altDeadSinceMs＝沒有其他傳輸的第一個時刻（單一路徑不用，傳 0）；videoAgeMs＝最近一次收到影像距今多久
// （sgAgeMs；UINT32_MAX＝這一場還沒收過）。單一路徑：滿 SG_FLAT_CTRL_GRACE_MS 一定結束；
// 影像已經 SG_FLAT_CTRL_NO_VIDEO_MS 沒有進來（真的斷線）也直接結束。
// 其他場次維持原本的 2 秒規則（altDeadSinceMs 為 0＝還沒開始計時）。
static inline bool sgCtrlDownTerminate(bool flatGrace, uint64_t downSinceMs, uint64_t altDeadSinceMs, uint64_t nowMs,
                                       uint32_t videoAgeMs) {
    if (flatGrace) {
        if (nowMs < downSinceMs) {
            return false;
        }
        const uint64_t downMs = nowMs - downSinceMs;
        if (downMs >= SG_FLAT_CTRL_GRACE_MS) {
            return true;
        }
        return videoAgeMs >= SG_FLAT_CTRL_NO_VIDEO_MS;
    }
    return altDeadSinceMs != 0 && nowMs >= altDeadSinceMs && nowMs - altDeadSinceMs >= 2000u;
}

// §RTT-LINK-MIN（2026-12-06）：2D 復原（IDR 重試、凍結 watchdog）用的往返時間。ENet 的平滑 RTT 在出口被掐過之後會被遲到的舊 ACK
// 拖住好幾十秒（2.0.441 實測限速解除後還停在 10 秒，連線的 PONG 早就回到 1 ms），凍結門檻因此被拉到 8 秒。多連線有已確認的
// PONG RTT 時取兩者較小的那個；沒有（linkRttMs < 0）就照舊用 ENet。
static inline uint32_t sgRecoveryRttMin(uint32_t enetRttMs, int linkRttMs) {
    if (linkRttMs >= 0 && (uint32_t)linkRttMs < enetRttMs) {
        return (uint32_t)linkRttMs;
    }
    return enetRttMs;
}

// ── §CTRL-RECONNECT-DROP ──
// IDR 請求／RFI／LTR ACK 從 ENet 送不出去之後怎麼辦
#define SG_SENDFAIL_DROP      0  // 這一則丟掉，場次繼續
#define SG_SENDFAIL_QUIC      1  // 改走 QUIC
#define SG_SENDFAIL_TERMINATE 2  // 結束這一場

// quicFallback：QUIC 可當控制通道；linksAlive：sgLinksAlive；reconnecting：控制連線正在重連
//（接收執行緒的重連迴圈在跑）。重連期間由重連迴圈決定要不要結束（別的傳輸連續 2 秒都不通才結束），
// 這裡不可以因為一則訊息送不出去就先結束。
//
// §CTRL-SENDFAIL-GRACE（2026-12-13）：還有一種情況不可以結束——ENet 的 peer 還在（接收執行緒還沒判逾時、
// 沒進重連），但底層已經送不出去（介面一瞬間沒有路由時 sendto／enet_host_service 直接失敗，不等 10 秒逾時）。
// 頭盔的兩條連線同時停頓一兩秒（換頻道、熱點搶無線電）就會走到這裡，原本直接收掉還救得回來的場次。
// quietMs：距離最近一次「還有路可通」多久（影像封包或多連線 PONG，取較近的那個；sgCtrlQuietMs 算，
// UINT32_MAX＝這一場還沒有任何證據）。寬限 SG_CTRL_SENDFAIL_GRACE_MS，期滿才照原本規則結束；
// 真的全斷時影像與控制都停在同一個時間點，約 10 秒後收場，和 §CTRL-FLAT-GRACE 一致。
#define SG_CTRL_SENDFAIL_GRACE_MS 10000u

// 影像年齡與多連線「最近一次 PONG 距今」（-1＝沒有連線收過 PONG）取較近的。兩者都沒有＝UINT32_MAX。
static inline uint32_t sgCtrlQuietMs(uint32_t videoAgeMs, int linksQuietMs) {
    if (linksQuietMs >= 0 && (uint32_t)linksQuietMs < videoAgeMs) {
        return (uint32_t)linksQuietMs;
    }
    return videoAgeMs;
}

// 這一則送不出去時可不可以只丟掉、不結束場次（lossStats 的 FEC 狀態與定期 ping 也用同一條規則）
static inline bool sgSendFailGrace(bool linksAlive, bool reconnecting, uint32_t quietMs) {
    return linksAlive || reconnecting || quietMs < SG_CTRL_SENDFAIL_GRACE_MS;
}

static inline int sgCtrlSendFailAction(bool quicFallback, bool linksAlive, bool reconnecting,
                                       uint32_t quietMs) {
    if (quicFallback) {
        return SG_SENDFAIL_QUIC;
    }
    if (sgSendFailGrace(linksAlive, reconnecting, quietMs)) {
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

// ── §FEC-STATUS-FAST ──
// FEC 狀態（0x5502）原本由 lossStats 執行緒每 100 ms 送一批（每批最多 8 份）。外地線路的容量突然掉下來時，host 要連續
// 幾幀「只收到一部分」的回報才降碼率（§VR-ABR-WAN-DROP），這一批最多晚 100 ms。收不齊的幀改成一排進佇列就叫醒
// VrSend 送出。限速有兩層：相鄰兩次提早送至少隔 SG_FECFAST_MIN_GAP_MS；提早送的份數用一個桶子管，容量
// SG_FECFAST_BURST 份、每 SG_FECFAST_REFILL_MS 補滿一次（和原本「每 100 ms 最多 8 份」同一個量）。桶子空了就等
// lossStats 的下一批，所以整體最多是原本的兩倍。區網與平面場次不啟用（sgFecFastSession），行為和原本逐位元相同。
// 最小間隔只是把同一幀幾個 FEC block 的狀態併成一次送：要比最短的幀週期（144 Hz＝6.9 ms）短，否則 host 要等的
// 「連續第四張收不齊」會在 client 多等將近一個幀週期。
#define SG_FECFAST_MIN_GAP_MS 5u
#define SG_FECFAST_BURST      8u
#define SG_FECFAST_REFILL_MS  100u

// 只在外地（STREAM_CFG_REMOTE：VPN 或非私有位址）的 VR 場次啟用；host 端對應的規則也只在外地成立
static inline bool sgFecFastSession(bool vrSession, bool remote) {
    return vrSession && remote;
}

// 這一份狀態說的是「收到的不夠還原」（含整幀沒到時合成的那一份）。參數是主機位元組順序。
// totalData＝0（還沒有任何一幀的資料）不算。
static inline bool sgFecStatusShort(uint32_t totalData, uint32_t recvData, uint32_t recvParity) {
    return totalData != 0 && recvData + recvParity < totalData;
}

typedef struct {
    bool want;        // 有收不齊的幀等著提早送
    bool primed;      // refillMs 有效
    bool sentOnce;    // lastMs 有效
    uint32_t credit;  // 一份＝SG_FECFAST_REFILL_MS；每毫秒補 SG_FECFAST_BURST；上限＝兩者相乘
    uint64_t refillMs;
    uint64_t lastMs;  // 上一次提早送的時刻
} SG_FECFAST;

static inline void sgFecFastReset(SG_FECFAST* s) {
    s->want = false;
    s->primed = false;
    s->sentOnce = false;
    s->credit = 0;
    s->refillMs = 0;
    s->lastMs = 0;
}

// 這一輪可以提早送幾份（0＝這一輪不送）。request＝這一輪有新的「收不齊」登記。
// *waitMs：回傳 0 而且還有東西等著送時＝最快幾毫秒後再來；其餘情況是 -1。
// 回傳大於 0 時呼叫端送完要呼叫 sgFecFastSpent（實際送了幾份，可以是 0）。
static inline uint32_t sgFecFastBudget(SG_FECFAST* s, bool request, uint64_t nowMs, int* waitMs) {
    const uint32_t cap = SG_FECFAST_BURST * SG_FECFAST_REFILL_MS;
    uint32_t n;

    *waitMs = -1;
    if (!s->primed) {
        s->primed = true;
        s->credit = cap;
    }
    else if (nowMs > s->refillMs) {
        const uint64_t gained = (nowMs - s->refillMs) * SG_FECFAST_BURST;
        s->credit = gained >= cap - s->credit ? cap : s->credit + (uint32_t)gained;
    }
    s->refillMs = nowMs;

    if (request) {
        s->want = true;
    }
    if (!s->want) {
        return 0;
    }
    if (s->sentOnce && nowMs >= s->lastMs && nowMs - s->lastMs < SG_FECFAST_MIN_GAP_MS) {
        *waitMs = (int)(SG_FECFAST_MIN_GAP_MS - (uint32_t)(nowMs - s->lastMs));
        return 0;
    }
    n = s->credit / SG_FECFAST_REFILL_MS;
    if (n == 0) {
        // 桶子空了：補到一份要多久（無條件進位，至少 1 ms）
        *waitMs = (int)((SG_FECFAST_REFILL_MS - s->credit + SG_FECFAST_BURST - 1u) / SG_FECFAST_BURST);
        return 0;
    }
    s->want = false;
    s->sentOnce = true;
    s->lastMs = nowMs;
    return n;
}

static inline void sgFecFastSpent(SG_FECFAST* s, uint32_t sent) {
    const uint32_t cost = sent * SG_FECFAST_REFILL_MS;
    s->credit = cost >= s->credit ? 0 : s->credit - cost;
}

// ── §FLAT-SPEC-LOSS ──
// 多連線的場次原本一律不做「依目前缺包數提早判定這一幀救不回」（speculative RFI）：另一條連線的那一份、或 host 的
// 補包可能幾毫秒後就到。2D 場次在兩者都不成立時（補包這一刻關著，而且實際在送影像的連線不到兩條）沒有東西可等，
// 不提早判定只是讓凍結多一個幀週期才開始恢復。這種時候照沒有多連線的場次處理；亂序保護（收到亂序封包後停用 60 秒、
// 判錯一次也停用）照舊。VR 場次不變。
static inline bool sgFlatSpecLoss(bool multiLink, bool vrSession, bool repairOn, bool holdDual) {
    return multiLink && !vrSession && !repairOn && !holdDual;
}

// ── §VR-RFI-EARLY ──
// 恢復點（帶 REFRESH_DONE 的那一幀）與它的通知（REFRESH_START）走不同通道，通知可能比較晚到。記住最近一張
// 恢復點，通知到時若那一張已經收過，就當場算恢復。呼叫端已確認掉幀都在這一波之前；下界用這一波的最後一幀，
// 被重啟的舊 wave 的恢復點不會被誤認。
static inline bool sgVrRefreshAlreadyDone(bool haveDone, uint32_t lastDone, uint32_t waveEnd) {
    return haveDone && (int32_t)(lastDone - waveEnd) >= 0;
}

// ── §RTP-PEER-GATE（§REVIEW-1224 S3-2）──
// 影音的 UDP socket 收得到任何位址送來的封包。已經收過 host 的封包之後，其他位址來的一律丟掉。
// host 自己也可能換位址（多張網卡、換路由）：host 已知的位址連續 1 秒沒有封包，就認其他位址，直到它又有封包為止。
// 來源是不是 host 由呼叫端比對；拿不到來源時當成 host。全部設 0 就是初始狀態。每個 socket 各用一份，只由收它的執行緒碰。
#define SG_PEER_GATE_HOLD_US 1000000u

typedef struct _SG_PEER_GATE {
    bool fresh;            // 上一個陌生封包之後，又收過 host 的封包
    uint64_t lastKnownUs;  // host 還有封包的最後時刻（到下一個陌生封包來時才記，平常不必讀時鐘）；0＝還沒收過
    uint32_t dropped;      // 丟掉幾個（給 log 用）
} SG_PEER_GATE;

static inline void sgPeerGateKnown(SG_PEER_GATE* g) {
    g->fresh = true;
}

// 來源不是 host 的封包：回傳 true＝照收
static inline bool sgPeerGateUnknown(SG_PEER_GATE* g, uint64_t nowUs) {
    if (g->fresh) {
        g->fresh = false;
        g->lastKnownUs = nowUs;
    }
    else if (g->lastKnownUs == 0 || nowUs >= g->lastKnownUs + SG_PEER_GATE_HOLD_US) {
        return true;
    }
    g->dropped++;
    return false;
}

// ── §RTP-FRAME-JUMP（§REVIEW-1224 S3-2）──
// 影像沒有加密時，幀號先過一道合理性檢查再交給佇列。幀號不可能長得比幀率快，所以往前跳要從額度扣：
//   - 每秒補兩倍幀率，最多存 1 秒的份（至少 64 幀）。每一幀都扣，正常串流用掉補進來的一半。幀率用這一場要求過的
//     最高值（VideoStream.c 的 videoPeakFps）：補幀場次開場只要一半或三分之一，停補時會中途要求完整幀率。
//   - 真的斷過（SG_JUMP_QUIET_US 沒有任何說得通的封包）：斷多久就補多久、不封頂，而且之後 2 秒內都不封頂——
//     恢復時路由器常常先吐出斷線前的幾個舊封包，然後才跳到現在的幀號，跳的時候離上一個封包並不久。
//   - 還是猜錯的保險：連續 SG_JUMP_CONFIRM_US 只有超過額度的封包、沒有任何接近目前幀號的，就是真的跳了，採納。
//     畫面還在走的時候，真的封包會一直來，不會成立。
// 落後的幀號算「說得通」（佇列自己會拒收），也讓額度照常封頂。換場、佇列重設時把 valid 設成 false 重新對齊。
#define SG_JUMP_MIN_CAP    64u
#define SG_JUMP_QUIET_US   500000u
#define SG_JUMP_LOOSE_US   2000000u
#define SG_JUMP_CONFIRM_US 300000u

typedef struct _SG_FRAME_JUMP {
    bool valid;
    uint32_t head;          // 收過最新的幀號
    uint64_t credit;        // 還能往前跳多少（單位是百萬分之一幀）
    uint64_t lastUs;        // 上一個說得通的封包
    uint64_t looseUntilUs;  // 在這之前額度不封頂
    uint64_t overSinceUs;   // 從什麼時候開始只有超過額度的封包；0＝沒有
    uint32_t rejected;      // 不採納的封包數（給 log 用；重新對齊不歸零）
} SG_FRAME_JUMP;

// 回傳 true＝這個幀號可以交給佇列
static inline bool sgFrameJumpOk(SG_FRAME_JUMP* g, uint32_t frame, int fps, uint64_t nowUs) {
    const uint32_t rate = fps > 0 ? (uint32_t)fps : 60u;
    const uint64_t cap = (uint64_t)(rate > SG_JUMP_MIN_CAP ? rate : SG_JUMP_MIN_CAP) * 1000000u;
    const uint32_t ahead = frame - g->head;
    // 差超過 2^30 才算落後；再往前的當成往前跳，額度不可能夠
    const uint64_t cost = ahead >= 0xC0000000u ? 0 : (uint64_t)ahead * 1000000u;
    uint64_t gap, have;

    if (!g->valid) {
        g->valid = true;
        g->head = frame;
        g->credit = cap;
        g->lastUs = nowUs;
        g->looseUntilUs = 0;
        g->overSinceUs = 0;
        return true;
    }
    gap = nowUs > g->lastUs ? nowUs - g->lastUs : 0;
    if (gap >= SG_JUMP_QUIET_US && g->credit > cap) {
        g->credit = cap;  // 上一次斷線補的不累積到這一次
    }
    have = g->credit + gap * rate * 2u;
    if (cost > have) {
        if (g->overSinceUs == 0) {
            g->overSinceUs = nowUs;
        }
        if (nowUs - g->overSinceUs < SG_JUMP_CONFIRM_US) {
            g->rejected++;
            return false;
        }
        have = cost + cap;
    }
    if (gap >= SG_JUMP_QUIET_US) {
        g->looseUntilUs = nowUs + SG_JUMP_LOOSE_US;
    }
    if (cost != 0) {
        g->head = frame;
    }
    g->credit = have - cost;
    if (nowUs >= g->looseUntilUs && g->credit > cap) {
        g->credit = cap;
    }
    g->lastUs = nowUs;
    g->overSinceUs = 0;
    return true;
}

// ── §CTRL-BYE ──
// 使用者主動停止串流時，ENet 控制連線若非連線中（或已由 QUIC failover 繞過），
// 決定要不要改走替代控制通道送出正常離開訊息（VIPLE_CTRL_BYE_PTYPE）。
#define SG_CTRL_BYE_NONE  0  // 不走替代通道（非主動停止、尚未開流、ENet 正常連線中、或沒有可用替代通道）
#define SG_CTRL_BYE_QUIC  1  // 走 QUIC 控制備援（QUIC_FLOW_INPUT 加密控制訊息）
#define SG_CTRL_BYE_MLINK 2  // 走多連線（VR／平面多連線的 VIPLE_VR_LINK_T_DATA）

static inline int sgCtrlByeFallback(bool userStop, bool controlStarted, bool encryptedControl,
                                    bool enetConnected, bool quicFallback, bool quicBypassEnet,
                                    bool multilinkAlive) {
    if (!userStop || !controlStarted) {
        return SG_CTRL_BYE_NONE;
    }
    // ENet 正常連線中且沒被 QUIC failover 繞過時，由既有的 ENet disconnect data 告知主機
    if (enetConnected && !quicBypassEnet) {
        return SG_CTRL_BYE_NONE;
    }
    if (quicFallback && encryptedControl) {
        return SG_CTRL_BYE_QUIC;
    }
    if (multilinkAlive) {
        return SG_CTRL_BYE_MLINK;
    }
    return SG_CTRL_BYE_NONE;
}
