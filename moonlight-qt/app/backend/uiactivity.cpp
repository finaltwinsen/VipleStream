// §HOST-ASLEEP：見 uiactivity.h

#include "uiactivity.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QMutex>
#include <QMutexLocker>

#include <atomic>
#include <chrono>

namespace {

int64_t steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

QMutex s_OpenHostLock;
QString s_OpenHost;                        // s_OpenHostLock
std::atomic<int64_t> s_LastInputMs {-1};   // -1＝還沒有

}  // namespace

void UiActivity::setOpenHost(const QString& uuid)
{
    // 事件過濾器第一次用到才裝（GUI 執行緒）；命令列串流的行程不會走到這裡
    static UiActivity* s_Filter = nullptr;
    if (s_Filter == nullptr && !uuid.isEmpty() && QCoreApplication::instance() != nullptr) {
        s_Filter = new UiActivity(QCoreApplication::instance());
        QCoreApplication::instance()->installEventFilter(s_Filter);
    }

    bool opened;
    {
        QMutexLocker locker(&s_OpenHostLock);
        opened = !uuid.isEmpty() && uuid != s_OpenHost;
        s_OpenHost = uuid;
    }
    if (opened) {
        // 點主機卡片的那一下發生在頁面打開之前，補記
        noteInput();
    }
}

void UiActivity::noteInput()
{
    s_LastInputMs.store(steadyMs(), std::memory_order_release);
}

bool UiActivity::activeFor(const QString& uuid)
{
    const int64_t last = s_LastInputMs.load(std::memory_order_acquire);
    if (last < 0 || steadyMs() - last > kActiveForMs) {
        return false;
    }
    QMutexLocker locker(&s_OpenHostLock);
    return !uuid.isEmpty() && uuid == s_OpenHost;
}

bool UiActivity::eventFilter(QObject* obj, QEvent* event)
{
    // 每個事件都會經過這裡：先用類型擋掉絕大多數
    switch (event->type()) {
    case QEvent::KeyPress:
        // 卡住的按鍵會一直自動重複，不算
        if (obj->isWindowType() && !static_cast<QKeyEvent*>(event)->isAutoRepeat()) {
            noteInput();
        }
        break;
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::Wheel:
    case QEvent::TouchBegin:
        if (obj->isWindowType()) {
            noteInput();
        }
        break;
    case QEvent::MouseMove:
        // 只看送到視窗的那一次（QQuickWindow 會再轉送給項目，座標不同）
        if (obj->isWindowType()) {
            const QPointF p = static_cast<QMouseEvent*>(event)->scenePosition();
            if (m_Gate.moved(p.x(), p.y(), steadyMs())) {
                noteInput();
            }
        }
        break;
    default:
        break;
    }
    return QObject::eventFilter(obj, event);
}
