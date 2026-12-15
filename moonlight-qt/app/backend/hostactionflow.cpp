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
      m_CountdownTimer(new QTimer(this))
{
    m_CountdownTimer->setInterval(1000);
    connect(m_CountdownTimer, &QTimer::timeout, this, [this]() {
        if (m_Stage != StagePrompt) {
            m_CountdownTimer->stop();
            return;
        }
        if (--m_Countdown > 0) {
            Q_EMIT changed();
            return;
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
    Q_EMIT changed();
}

void HostActionFlow::begin(const QString& appName, const VrHostHold::Target& target)
{
    m_Generation++;
    m_AppName = appName;
    m_Task.clear();
    m_Ready = false;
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
    if (!st.task.isEmpty() && st.task != m_Task) {
        m_Task = st.task;
        Q_EMIT changed();
    }
    if (purpose == 0) {
        // 倒數期間主機已經 ready（使用者在主機前面自己按掉了）：直接回 VR
        if (st.state == VrHostHold::State::Ready && m_Stage == StagePrompt) {
            const QString app = m_AppName;
            setStage(StageNone, "already ready - back to VR");
            Q_EMIT vrRequested(app);
        }
        return;
    }
    if (purpose == 1 && m_Stage == StageStillWaiting) {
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
