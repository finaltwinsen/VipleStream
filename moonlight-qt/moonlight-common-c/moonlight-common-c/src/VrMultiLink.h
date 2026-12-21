// VipleStream 2.0 §VR-MULTILINK：VR session 的多連線（client 端）。
//
// client 的每張網卡各開一條連線（專用的影像／音訊 UDP socket），server 在每條連線各送一份影像與音訊，
// 這裡把所有 socket 收到的封包餵進同一個佇列（重複的由既有的 RTP 序號檢查丟掉）；追蹤（0x5506）加密後
// 在每條連線各送一份。線上格式見 VipleVr.h 的「§VR-MULTILINK」段落。
//
// 只在 StreamConfig.vrFlags 帶 VIPLE_VR_SF_MULTILINK（server 在 /launch 回了 multilink=1）時啟用；
// 沒啟用時所有函式都是 no-op，影像／音訊／追蹤走原本的單一路徑（行為完全不變）。
// 網卡列舉依賴 PlatformNetIf，所以只在 VIPLE_MPQUIC 建置有實作。
#pragma once

#include "Limelight-internal.h"
#include "VrRepairRtt.h"

#ifdef __cplusplus
extern "C" {
#endif

// 連線準備：找出連線、建立 socket。在 control stream 連上之後、影像串流啟動之前呼叫。回傳連線數（0＝不啟用）。
int vrmlPrepare(void);
// 送 LINK_HELLO、啟動 ping 執行緒（vrmlPrepare 回傳 > 0 才有作用）。
void vrmlStart(void);
// 停掉 ping 執行緒並關閉 socket。必須在影像與音訊接收執行緒都結束之後呼叫。
void vrmlStop(void);
// 連線數（0＝沒啟用）
int vrmlLinkCount(void);

// ControlStream 收到 0x5508 的 TLV 時呼叫：只處理 LINK_READY，其餘略過。
void vrmlOnS2C(const unsigned char* tlv, int len);

// 影像接收執行緒：同時等原本的 socket 與所有連線的影像 socket。
// 回傳值與 recvUdpSocket 相同（> 0 資料長度、0 逾時、< 0 錯誤）；*linkIdx＝-1 表示原本的 socket，否則是連線索引。
// timeoutUs > 0＝這一次最多等這麼久（佇列有封包在等期限時用）；≤ 0＝預設的 UDP_RECV_POLL_TIMEOUT_MS。
// §PERF-1113：單位是微秒（原本是毫秒；Linux 會照微秒等，其他平台進位到毫秒）。
// §PERF-1113：direct≠NULL 時不複製到 buffer，改把封包所在的位置寫到 *direct——指到連線層自己的暫存，
// 只到下一次呼叫 vrmlRecvVideo 之前有效、內容不可改（影像有加密時用：呼叫端直接從那裡解密到自己的緩衝）。
int vrmlRecvVideo(SOCKET legacy, char* buffer, int size, int* linkIdx, int timeoutUs, char** direct);
// 這個封包被佇列採用（先到的那一份）
void vrmlNoteVideoUsed(int linkIdx);
// 最近（約 200 ms）實際在送影像的連線數：探測中的連線每秒只送一幀，不算。少於 2 時跨幀等待沒有東西可等。
int vrmlVideoCarrying(void);

// §VR-LINK-GRACE：有沒有任何一條連線最近還收得到 PONG（ENet 斷線時用來決定要不要撐住 session）
int vrmlAnyAlive(void);
// §VR-LINK-REHOME：已確認的連線裡，找一條 server 位址和 exclude 不同的，把它的 server 位址（IPv4，port 0）寫到 out。
// 回 1＝有。ENet 控制連線重連時，session 位址連不上就改連這個位址。
int vrmlOtherAliveServer(const struct sockaddr_storage* exclude, struct sockaddr_storage* out);
// §VR-CTRL-ROUTE：連到這個 host 位址（IPv4）的連線狀態。-1＝沒有連到它的連線、0＝有但 1 s 內沒收到 PONG、1＝通
int vrmlServerAddrState(const struct sockaddr_storage* addr);

// §CTRL-LINK-LOCAL（2026-11-18）：以「本機位址」認連線。控制連線（ENet）走的是哪一張網卡，就看那張網卡的那條連線
// 多久沒收到 PONG——兩張網卡在同一個網段（桌機的有線＋Wi-Fi）時，兩條連線的 server 位址相同，用 server 位址分不出來。
// 回傳毫秒；沒有那個本機位址的連線回 -1。
int vrmlLinkQuietMsByLocal(const struct sockaddr_storage* local);
// §CTRL-LINKS-STALE（2026-12-06）：所有連線裡最近一次 PONG 距今多久（毫秒，封頂 60000）；沒有任何一條收過 PONG 回 -1
int vrmlLinksQuietMs(void);
// §CTRL-HOST-GONE（2026-12-06）：host 在 PONG 附 VIPLE_VR_LINK_PONG_F_CTRL_GONE（它那端的控制連線已經不在）已經連續多久，
// 各條連線取最大（毫秒）；沒有任何一條在說回 -1。只算往返 < 1 s 的 PONG（StreamGuards.h 的 sgCtrlGoneOnPong）
int vrmlCtrlGoneMs(void);
// 控制連線重連時呼叫：之前送出的 PING 換回來的 PONG 不再算數、各條連線的狀態歸零
void vrmlCtrlGoneReset(void);
// 找一條「已確認、本機位址不是 excludeLocal」的連線（先找不走 VPN 的）。回傳 1＝找到，填 server 位址、本機位址、介面名稱
// 這個本機位址的那條連線是不是頭盔自己的串流轉接器熱點（專用鏈路）
int vrmlLocalIsDedicated(const struct sockaddr_storage* local);
// §HOTSPOT-VERIFY（2026-11-19）：有沒有一條「已確認（最近收得到 PONG）」的連線走頭盔自己的熱點介面。
// app 用它判斷這一場的 server 是不是真的掛在熱點上（熱點上有別台裝置不算）。可從任何執行緒呼叫。
int vrmlDedicatedConfirmed(void);
int vrmlPickOtherAlive(const struct sockaddr_storage* excludeLocal, struct sockaddr_storage* serverOut,
                       struct sockaddr_storage* localOut, char* ifNameOut, int ifNameLen);
// 同一份統計的另外兩個面向（只在影像接收執行緒呼叫）：哪幾條在送（bit i＝連線索引 i），以及每條連線平常比最先
// 送到的那條晚多久（us；每一幀比各條連線第一個封包的到達時刻）。§VR-LINK-REPAIR 用來決定回報缺包的時機。
int vrmlVideoCarryMask(void);
uint32_t vrmlVideoLinkLagUs(int linkIdx);
// 音訊接收執行緒：同上，但不分連線
int vrmlRecvAudio(SOCKET legacy, char* buffer, int size);

// 追蹤：加密後在每條已確認的連線各送一份。回傳送出的份數；0＝沒有可用連線，呼叫端改走 ENet。
int vrmlSendTracking(const void* sample, int length);

// §VR-LINK-CTRL：server 同意的話（LINK_READY 尾端的 hubCaps），把一則 0x5507 TLV 加密後在每條已確認的連線各送一份。
// 回傳送出的份數；0＝沒協商這個功能或沒有可用連線，呼叫端改走 ENet。只給時間敏感、掉了也無妨的訊息（LOSS、LATCH、NACK）：
// session 位址那條鏈路變弱時，這些訊息走 ENet 會掉或晚到。非阻塞，不碰 enetMutex，任何執行緒都可以呼叫。
int vrmlSendCtrl(const unsigned char* tlv, int length);
// §CTRL-BYE：ENet 控制連線不可用時，把正常離開訊息（VIPLE_CTRL_BYE_PTYPE）加密後在每條已確認的連線各送一份。
// 不依賴 VIPLE_VR_LINK_F_CTRL，VR 與平面多連線皆可用。回傳送出的份數；非阻塞，盡力而為。
int vrmlSendBye(uint32_t reason);
// 已確認連線裡最小的往返時間（ms，無條件進位）；沒協商 §VR-LINK-CTRL 或沒有已確認的連線時回 -1
int vrmlCtrlRttMs(void);
// §PERF-1113：同上，但用呼叫端已經讀過的時刻（PltGetMillis 的值；0＝自己讀）
int vrmlCtrlRttMsAt(uint64_t nowMs);
// §VR-REPAIR-RTT：正在送影像的連線（mask＝vrmlVideoCarryMask()；0＝還不知道哪條在送，看全部）最近 VRRR_RTT_WIN 筆
// 往返時間的最小／中位數／第二大。只算已確認、有樣本的連線；在送的那條沒有樣本就回 false。只在影像接收執行緒呼叫。
bool vrmlRepairRtt(unsigned mask, VRRR_RTT_STATS* out);
bool vrmlRepairRttAt(unsigned mask, VRRR_RTT_STATS* out, uint64_t nowMs);  // §PERF-1113：nowMs 同 vrmlCtrlRttMsAt
// server 同意啟用的連線層功能（VIPLE_VR_LINK_F_*；LINK_READY 之前是 0）
int vrmlFeatures(void);
// §VR-LINK-REPAIR：server 回了 REPAIR_GONE（某個 block 補不了）時取出一次。只在影像接收執行緒呼叫。
bool vrmlTakeGone(uint32_t* frame, uint8_t* block);

#ifdef __cplusplus
}
#endif
