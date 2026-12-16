// §HOST-ASLEEP：見 hostwake.h

#include "hostwake.h"
#include "nvcomputer.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QSettings>
#include <QThreadPool>
#include <QVector>

#include <memory>

namespace {

constexpr qint64 kResendAfterMs = 60000;

// 同 ComputerManager 的建構子：有備份代表上次存到一半，備份才是完整的
QVector<std::shared_ptr<NvComputer>> savedHosts()
{
    QVector<std::shared_ptr<NvComputer>> out;
    QSettings settings;
    int count = settings.beginReadArray("hostsbackup");
    if (count == 0) {
        settings.endArray();
        count = settings.beginReadArray("hosts");
    }
    for (int i = 0; i < count; i++) {
        settings.setArrayIndex(i);
        out.append(std::make_shared<NvComputer>(settings));
    }
    settings.endArray();
    return out;
}

// 0＝不是這台、1＝位址對、2＝位址與埠都對（HTTPS 埠固定是 HTTP 埠－5）
int matchScore(const NvComputer& host, const QString& address, int httpsPort)
{
    int best = 0;
    QVector<NvAddress> addresses = host.uniqueAddresses();
    addresses += host.lanAddresses;  // §LAN-PREF：區網優先時用的位址不在 uniqueAddresses() 裡
    for (const NvAddress& a : addresses) {
        if (a.address().compare(address, Qt::CaseInsensitive) == 0) {
            best = qMax(best, int(a.port()) - 5 == httpsPort ? 2 : 1);
        }
    }
    return best;
}

}  // namespace

std::function<bool()> HostWake::senderFor(const QUrl& url)
{
    std::shared_ptr<NvComputer> found;
    int bestScore = 0;
    bool ambiguous = false;
    for (const auto& host : savedHosts()) {
        const int score = matchScore(*host, url.host(), url.port(443));
        if (score > bestScore) {
            bestScore = score;
            found = host;
            ambiguous = false;
        }
        else if (score > 0 && score == bestScore) {
            // 兩台共用同一個公網位址：分不出是哪一台，不要叫醒別台
            ambiguous = true;
        }
    }
    if (!found || ambiguous || found->macAddress.size() != 6) {
        qInfo() << "[VIPLE-UI-HOST] video: no wake-up available for this PC"
                << (!found ? "(not in the saved host list)" : ambiguous ? "(more than one saved host has this address)"
                                                                        : "(MAC address unknown)");
        return {};
    }

    struct Sent {
        QMutex lock;
        QElapsedTimer at;  // 沒送過＝無效
    };
    auto sent = std::make_shared<Sent>();
    return [found, sent]() {
        {
            QMutexLocker locker(&sent->lock);
            if (sent->at.isValid() && sent->at.elapsed() < kResendAfterMs) {
                return true;
            }
            sent->at.start();
        }
        qInfo() << "[VIPLE-UI-HOST] video: the PC stopped answering, waking host=" << found->name;
        // wake() 可能要查使用者自己填的主機名稱，不能卡住讀影片的執行緒
        QThreadPool::globalInstance()->start([found]() {
            found->wake();
        });
        return true;
    };
}
