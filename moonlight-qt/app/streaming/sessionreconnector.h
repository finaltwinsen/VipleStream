#pragma once

#include "backend/nvaddress.h"
#include "backend/nvapp.h"

#include <QObject>
#include <QTimer>

#include <memory>

class NvComputer;
class Session;
class StreamingPreferences;
struct ReconnectShared;

// §AUTO-RECONNECT：串流頁（StreamSegue.qml）用。網路斷掉的場次結束後，在背景每秒問一次主機；
// 連得到而且同一個 app 還在跑就回報可以接回，等不到或 app 已經不在就回報放棄。規則在 autoreconnect.h。
// 原本的位址連不到時也試主機的其他已知位址（換了網路）；接回去用的是回答的那個位址
class SessionReconnector : public QObject
{
    Q_OBJECT

public:
    explicit SessionReconnector(QObject* parent = nullptr);
    ~SessionReconnector() override;

    // 把這一場的主機、app 與設定記下來並開始問。之後 session 被回收也沒關係。GUI 執行緒
    Q_INVOKABLE void begin(Session* session);
    // 頭盔 VR 介面用：場次在子行程裡，只知道它用的位址與 app。computer 是清單裡的那一台（其他位址與憑證從這裡來）；
    // 找不到時給 nullptr：只問這一個位址的 HTTP serverinfo（有目前執行的 app）
    void begin(const NvAddress& address, int appId, NvComputer* computer);
    Q_INVOKABLE void cancel();
    // finished(true) 之後才可以呼叫。用同一台主機、同一個 app、同一份設定建新的場次（跟 AppModel::createSessionForApp 一樣交給 QML 管）
    Q_INVOKABLE Session* createSession();
    // finished(true) 之後才有意義：回答的那個位址。重開那一場要用它
    NvAddress reachedAddress() const;

signals:
    void finished(bool hostReady);

private:
    void start(const NvAddress& address, int appId);
    void refreshHost();

    NvComputer* m_Computer = nullptr;
    NvApp m_App;
    StreamingPreferences* m_Preferences = nullptr;
    NvAddress m_Current;
    QTimer m_Refresh;  // 等待期間輪詢可能找到新的位址
    std::shared_ptr<ReconnectShared> m_Shared;  // 目前這一輪；跟背景工作共用
};
