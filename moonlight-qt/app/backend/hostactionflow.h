#pragma once

#include "vrhosthold.h"

#include <QObject>
#include <QString>

class QTimer;

// §VR-HOST-ACTION（2026-12-07，規格 docs/specs/vr_host_action.md 第 5 節）：頭盔 VR 介面裡，VR 串流因為主機上的
// Steam 對話框（code 24）結束之後，到「開主機桌面讓使用者處理 → 處理完回到 VR」的整段流程（狀態機與查詢）。
// 怎麼開子行程由 VrLauncher 負責（接 desktopRequested／vrRequested）；提示面板在 gui/AppContent.qml。
//
// 流程：begin() → Prompt（倒數 3 秒，同時查 /viplevrhold 拿 task）→ desktopRequested → VrLauncher 開 xr-desktop 子行程
// （--vr-host-action）後呼叫 desktopStarted() → Desktop（子行程自己每 2 秒查，waiting 時在虛擬螢幕前提示；ready 時
// 印記號並結束，VrLauncher 呼叫 noteReady()）→ 子行程結束時 VrLauncher 呼叫 desktopEnded()
// → ready：vrRequested(app)；還在 waiting（使用者自己結束了桌面）：StillWaiting（面板給「再開一次桌面」「取消」）；
// none／查不到：結束。cancel() 在任何階段都送 /viplevrhold?cancel=1 並結束。全部在介面執行緒呼叫。
class HostActionFlow : public QObject
{
    Q_OBJECT

    Q_PROPERTY(int stage READ stage NOTIFY changed)
    Q_PROPERTY(QString appName READ appName NOTIFY changed)
    Q_PROPERTY(QString taskText READ taskText NOTIFY changed)
    Q_PROPERTY(bool accountInUse READ accountInUse NOTIFY changed)
    Q_PROPERTY(int countdown READ countdown NOTIFY changed)

public:
    enum Stage {
        StageNone = 0,
        StagePrompt = 1,        // 提示＋倒數
        StageDesktop = 2,       // 桌面串流在跑（頭盔畫面是子行程的，面板不顯示）
        StageStillWaiting = 3,  // 桌面串流結束了、Steam 還在等
    };
    Q_ENUM(Stage)

    static HostActionFlow* get();

    int stage() const { return m_Stage; }
    QString appName() const { return m_AppName; }
    // 依 Steam 的步驟名稱給使用者看的說明（ShowEula＝授權合約，其他給通用說明）
    QString taskText() const;
    // 同一個 Steam 帳號正在別台裝置上玩，而且主機桌面上沒有對話框可以按（主機說的）
    bool accountInUse() const { return m_NoDialog; }
    int countdown() const { return m_Countdown; }

    // 開始（VR 串流已經因為 code 24 結束）。target＝這台主機的 HTTPS 位址（查詢與取消用；無效時照走，只是查不到）
    void begin(const QString& appName, const VrHostHold::Target& target);

    // VrLauncher 回報
    void desktopStarted();
    void desktopFailed();
    void noteReady();
    void desktopEnded();

    Q_INVOKABLE void cancel();
    Q_INVOKABLE void openDesktopNow();   // 跳過倒數，或 StillWaiting 時再開一次桌面

    Q_INVOKABLE void startAgain();       // accountInUse：使用者結束另一台的遊戲之後再開一次（主機會取代還在等的那一次）

    static constexpr int kCountdownSec = 3;
    static constexpr int kPollMs = 3000;

signals:
    void changed();
    void desktopRequested();
    void vrRequested(const QString& appName);

private:
    explicit HostActionFlow(QObject* parent = nullptr);
    void setStage(Stage s, const char* why);
    // purpose：0＝開始時拿 task、1＝桌面結束後決定下一步、2＝取消、3＝面板停在 StillWaiting 時定時問
    void queryAsync(int purpose);
    void onQueryResult(const VrHostHold::Status& st, int purpose, int generation);

    Stage m_Stage = StageNone;
    QString m_AppName;
    QString m_Task;
    int m_Countdown = 0;
    bool m_Ready = false;
    VrHostHold::Target m_Target;
    bool m_NoDialog = false;
    int m_FirstQueryLeft = 0;     // 第一次查詢（失敗重試一次）還有幾次可以送；結果回來前倒數不開桌面
    bool m_FirstQueryBusy = false;
    bool m_PollBusy = false;
    QTimer* m_CountdownTimer = nullptr;
    QTimer* m_PollTimer = nullptr;
    int m_Generation = 0;  // begin()／cancel() 一次加一：舊的查詢結果回來時不套用
};
