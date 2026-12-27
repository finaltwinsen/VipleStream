#pragma once

#include "nvaddress.h"

#include <QSslCertificate>
#include <QString>

// §VR-HOST-ACTION（2026-12-07，規格 docs/specs/vr_host_action.md）：VR 場次開遊戲時 Steam 在主機桌面跳對話框
// （授權合約等），server 送 STATE ERROR code 24 並把這次啟動留著（HOLD）。這裡是 client 端共用的部分：
//   - 主機的 HTTPS 端點 /viplevrhold 的查詢與取消（需要配對憑證；主機依憑證只回這台頭盔自己的 HOLD）
//   - 回應的解析（純函式）
//   - 「最近一次要開 VR 的主機」：AppModel::vrLaunchTarget() 每次開串流前設定，VR 介面（VrLauncher）之後查詢與取消用
// 查詢是阻塞的（NvHTTP 跑自己的事件迴圈），一律丟到 QThreadPool 做，不要在介面執行緒呼叫 query()。
namespace VrHostHold {

enum class State {
    Unknown,  // 查不到（網路錯誤、舊 server 沒有這個端點、回應格式不對）
    None,     // 沒有 HOLD（或被取消、逾時、遊戲結束了）
    Waiting,  // Steam 還在主機上等使用者處理
    Ready,    // 處理完了、遊戲接上了，等頭盔回來接
};

struct Status {
    State state = State::Unknown;
    int appId = 0;          // server 端的 app id（/launch 用的那個）
    QString steamAppId;
    QString appName;
    QString task;           // Steam 的步驟名稱，原樣（例：ShowEula）
    int seconds = -1;       // HOLD 已經多久；沒有＝-1
    bool noDialog = false;  // 主機桌面上沒有對話框可以回答（同一個 Steam 帳號正在別台裝置上玩）；舊主機沒有這一欄
};

struct Target {
    NvAddress address;
    quint16 httpsPort = 0;
    QSslCertificate serverCert;
    bool valid() const { return !address.isNull() && httpsPort != 0 && !serverCert.isNull(); }
};

// 解析 /viplevrhold 的 XML（status_code 不是 200 或沒有 <state> → Unknown）。不丟例外
Status parse(const QString& xml);

// 阻塞查詢（cancel＝順便取消這個頭盔的 HOLD）。網路錯誤回 Unknown，不丟例外。只在背景執行緒呼叫
Status query(const Target& target, bool cancel, int timeoutMs = 4000);

const char* stateName(State s);

// 最近一次要開串流的主機（任何執行緒）
void setTarget(const NvAddress& address, quint16 httpsPort, const QSslCertificate& serverCert);
Target target();

// 這個串流行程是 VR 介面為了 HOLD 開的（命令列 --vr-host-action）。main() 在串流開始前設定：
//   - CLI 啟動不因「主機上有別的 app 在跑」擋下（HOLD 期間主機回報的執行中 app 是那款 VR 遊戲；主機會放行）
//   - XR 桌面（2D 串流）每 2 秒查 /viplevrhold：waiting 時在虛擬螢幕前顯示一行提示；ready 時在 stderr 印
//     kChildReadyMarker 並結束串流，VR 介面看到就對同一款遊戲重開 VR 串流
void setChildMode(bool on);
bool childMode();
// 這個串流行程是頭盔 VR 介面開的子行程（--xr-handback）：code 24 時只印記號給介面，不在本行程走流程
void setShellChild(bool on);
bool shellChild();

// 子行程 → VR 介面（stderr 一整行）。VR 串流收到 code 24 時印 kChildHostActionMarker；
// XR 桌面查到 ready 時印 kChildReadyMarker
constexpr const char* kChildHostActionMarker = "VIPLE-VR-HOST-ACTION";
constexpr const char* kChildReadyMarker = "VIPLE-VR-HOST-ACTION READY";

}  // namespace VrHostHold
