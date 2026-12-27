#include "hostactionflow.h"

#include "SDL_compat.h"

#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>

namespace {
HostActionFlow* s_Instance = nullptr;

const char* stageName(int s)
{
    switch (s) {
    case HostActionFlow::StagePrompt:
        return "prompt";
    case HostActionFlow::StageDesktop:
        return "desktop";
    case HostActionFlow::StageStillWaiting:
        return "still-waiting";
    default:
        return "none";
    }
}
}  // namespace

HostActionFlow* HostActionFlow::get()
{
    if (s_Instance == nullptr) {
        // 跟著 qApp 結束；QML 那邊是 C++ 擁有（main.cpp 註冊 singleton 時設定）
        s_Instance = new HostActionFlow(QCoreApplication::instance());
    }
    return s_Instance;
}

HostActionFlow::HostActionFlow(QObject* parent)
    : QObject(parent),
      m_CountdownTimer(new QTimer(this)),
      m_PollTimer(new QTimer(this))
{
    m_PollTimer->setInterval(kPollMs);
    connect(m_PollTimer, &QTimer::timeout, this, [this]() {
        if (!m_PollBusy) {
            m_PollBusy = true;
            queryAsync(3);
        }
    });
    m_CountdownTimer->setInterval(1000);
    connect(m_CountdownTimer, &QTimer::timeout, this, [this]() {
        if (m_Stage != StagePrompt) {
            m_CountdownTimer->stop();
            return;
        }
        if (m_Countdown > 1) {
            m_Countdown--;
            Q_EMIT changed();
            return;
        }
        if (m_FirstQueryBusy) {
            return;  // 還不知道主機桌面上有沒有對話框：等查詢回來（逾時 4 秒、重試一次）再決定
        }
        m_CountdownTimer->stop();
        m_Countdown = 0;
        Q_EMIT changed();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] opening the host desktop for %s",
                    m_Task.isEmpty() ? "(unknown task)" : qPrintable(m_Task));
        Q_EMIT desktopRequested();
    });
}

QString HostActionFlow::taskText() const
{
    if (m_Task.compare(QLatin1String("ShowEula"), Qt::CaseInsensitive) == 0) {
        return tr("license agreement");
    }
    if (accountInUse()) {
        return tr("this Steam account is playing a game on another device - quit that game, then start this one again");
    }
    return tr("a Steam dialog that needs an answer");
}

void HostActionFlow::setStage(Stage s, const char* why)
{
    if (s == m_Stage) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] flow %s -> %s (%s)", stageName(m_Stage), stageName(s), why);
    m_Stage = s;
    if (s != StagePrompt) {
        m_CountdownTimer->stop();
    }
    if (s == StageStillWaiting) {
        m_PollTimer->start();
    }
    else {
        m_PollTimer->stop();
    }
    Q_EMIT changed();
}

void HostActionFlow::begin(const QString& appName, const VrHostHold::Target& target)
{
    m_Generation++;
    m_AppName = appName;
    m_Task.clear();
    m_NoDialog = false;
    m_Ready = false;
    m_PollBusy = false;
    m_FirstQueryLeft = 1;
    m_FirstQueryBusy = true;
    m_Target = target;
    m_Countdown = kCountdownSec;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] Steam on the host is waiting for the user - %d s until the desktop opens",
                kCountdownSec);
    setStage(StagePrompt, "VR stream ended with host action required");
    Q_EMIT changed();
    m_CountdownTimer->start();
    queryAsync(0);
}

void HostActionFlow::openDesktopNow()
{
    if (m_Stage != StagePrompt && m_Stage != StageStillWaiting) {
        return;
    }
    m_CountdownTimer->stop();
    m_Countdown = 0;
    Q_EMIT changed();
    Q_EMIT desktopRequested();
}

void HostActionFlow::startAgain()
{
    if (m_Stage != StageStillWaiting) {
        return;
    }
    // 不送取消：主機收到同一款的啟動時自己收掉還在等的那一次
    const QString app = m_AppName;
    m_Generation++;
    setStage(StageNone, "the user starts the game again");
    Q_EMIT vrRequested(app);
}

void HostActionFlow::desktopStarted()
{
    m_Ready = false;
    setStage(StageDesktop, "desktop stream started");
}

void HostActionFlow::desktopFailed()
{
    if (m_Stage == StageNone) {
        return;
    }
    setStage(StageStillWaiting, "desktop stream did not start");
}

void HostActionFlow::noteReady()
{
    if (m_Stage == StageDesktop) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] desktop stream reports the game is ready");
        m_Ready = true;
    }
}

void HostActionFlow::desktopEnded()
{
    if (m_Stage != StageDesktop) {
        return;
    }
    if (m_Ready) {
        const QString app = m_AppName;
        setStage(StageNone, "ready - back to VR");
        Q_EMIT vrRequested(app);
        return;
    }
    // 使用者自己結束了桌面（或桌面串流出錯）：問一次主機再決定。結果回來之前面板顯示「還在等」
    setStage(StageStillWaiting, "desktop stream ended - checking the host");
    queryAsync(1);
}

void HostActionFlow::cancel()
{
    if (m_Stage == StageNone) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] cancelled by the user");
    // §REVIEW-1215 R046：不修——cancel（purpose=2）若在全域池延遲執行，可能取消到下一輪已開始的 HOLD；
    // 要先確認實際延遲窗口與新流程重入時序，才能決定改專用佇列或伺服器端防護
    queryAsync(2);
    m_Generation++;
    setStage(StageNone, "cancelled");
}

void HostActionFlow::queryAsync(int purpose)
{
    const VrHostHold::Target target = m_Target;
    const int generation = m_Generation;
    QPointer<HostActionFlow> self(this);
    QThreadPool::globalInstance()->start([self, target, purpose, generation]() {
        const VrHostHold::Status st = VrHostHold::query(target, purpose == 2);
        if (purpose == 2 || QCoreApplication::closingDown()) {
            return;  // 取消：結果不用
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, st, purpose, generation]() {
            if (!self.isNull()) {
                self->onQueryResult(st, purpose, generation);
            }
        }, Qt::QueuedConnection);
    });
}

void HostActionFlow::onQueryResult(const VrHostHold::Status& st, int purpose, int generation)
{
    if (generation != m_Generation) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] host hold is %s (task=%s, %d s)", VrHostHold::stateName(st.state),
                st.task.isEmpty() ? "-" : qPrintable(st.task), st.seconds);
    if (st.state != VrHostHold::State::Unknown && (st.task != m_Task || st.noDialog != m_NoDialog) && !st.task.isEmpty()) {
        m_Task = st.task;
        m_NoDialog = st.noDialog;
        Q_EMIT changed();
    }
    if (purpose == 0) {
        if (st.state == VrHostHold::State::Unknown && m_Stage == StagePrompt && m_FirstQueryLeft > 0) {
            m_FirstQueryLeft--;
            queryAsync(0);
            return;
        }
        m_FirstQueryBusy = false;
        // 倒數期間主機已經 ready（使用者在主機前面自己按掉了）：直接回 VR
        if (st.state == VrHostHold::State::Ready && m_Stage == StagePrompt) {
            const QString app = m_AppName;
            setStage(StageNone, "already ready - back to VR");
            Q_EMIT vrRequested(app);
        }
        else if (m_Stage == StagePrompt && accountInUse()) {
            // 不自動切去桌面：那裡沒有東西可以回答。留在面板上，使用者仍可自己開桌面或取消
            setStage(StageStillWaiting, "the Steam account is in use on another device");
        }
        return;
    }
    if (purpose == 3) {
        m_PollBusy = false;
        if (st.state == VrHostHold::State::Unknown) {
            return;  // 一次沒問到不關面板
        }
    }
    if ((purpose == 1 || purpose == 3) && m_Stage == StageStillWaiting) {
        if (st.state == VrHostHold::State::Ready) {
            const QString app = m_AppName;
            setStage(StageNone, "ready - back to VR");
            Q_EMIT vrRequested(app);
        }
        else if (st.state != VrHostHold::State::Waiting) {
            // none（被取消、逾時、遊戲結束）或查不到：不再提示，回 App 清單
            setStage(StageNone, "the host has no hold any more");
        }
    }
}
