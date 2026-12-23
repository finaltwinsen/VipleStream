#pragma once

#include "backend/nvaddress.h"
#include "backend/nvapp.h"

#include <QObject>
#include <QSslCertificate>

#include <atomic>
#include <memory>

class NvComputer;
class Session;
class StreamingPreferences;

// §AUTO-RECONNECT：串流頁（StreamSegue.qml）用。網路斷掉的場次結束後，在背景每秒問一次主機；
// 連得到而且同一個 app 還在跑就回報可以接回，等不到或 app 已經不在就回報放棄。規則在 autoreconnect.h
class SessionReconnector : public QObject
{
    Q_OBJECT

public:
    explicit SessionReconnector(QObject* parent = nullptr);
    ~SessionReconnector() override;

    // 把這一場的主機、app 與設定記下來並開始問。之後 session 被回收也沒關係。GUI 執行緒
    Q_INVOKABLE void begin(Session* session);
    // 頭盔 VR 介面用：場次在子行程裡，只知道位址與 app。沒有憑證，問的是 HTTP 的 serverinfo（有目前執行的 app）
    void begin(const NvAddress& address, int appId);
    Q_INVOKABLE void cancel();
    // finished(true) 之後才可以呼叫。用同一台主機、同一個 app、同一份設定建新的場次（跟 AppModel::createSessionForApp 一樣交給 QML 管）
    Q_INVOKABLE Session* createSession();

signals:
    void finished(bool hostReady);

private:
    void start(const NvAddress& address, uint16_t httpsPort, const QSslCertificate& cert, int appId);

    NvComputer* m_Computer = nullptr;
    NvApp m_App;
    StreamingPreferences* m_Preferences = nullptr;
    std::shared_ptr<std::atomic<bool>> m_Cancel;
};
