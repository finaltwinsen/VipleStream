#include "computerseeker.h"
#include "computermanager.h"
#include "settings/streamingpreferences.h"
#include <QTimer>
#include <QReadLocker>

ComputerSeeker::ComputerSeeker(ComputerManager *manager, QString computerName, QObject *parent)
    : QObject(parent), m_ComputerManager(manager), m_ComputerName(computerName),
      m_TimeoutTimer(new QTimer(this))
{
    // VipleStream: Only auto-wake if user enabled the preference (default: off).
    if (StreamingPreferences::get(nullptr)->autoWakeOnLan) {
        const auto computers = m_ComputerManager->getComputers();
        for (NvComputer* computer : computers) {
            if (this->matchComputer(computer)) {
                computer->wake();
            }
        }
    }

    m_TimeoutTimer->setSingleShot(true);
    connect(m_TimeoutTimer, &QTimer::timeout,
            this, &ComputerSeeker::onTimeout);
    connect(m_ComputerManager, &ComputerManager::computerStateChanged,
            this, &ComputerSeeker::onComputerUpdated);
}

void ComputerSeeker::start(int timeout)
{
    m_TimeoutTimer->start(timeout);
    // Seek desired computer by both connecting to it directly (this may fail
    // if m_ComputerName is UUID, or the name that doesn't resolve to an IP
    // address) and by polling it using mDNS, hopefully one of these methods
    // would find the host
    m_ComputerManager->addNewHostManually(m_ComputerName);
    m_ComputerManager->startPolling();
}

void ComputerSeeker::onComputerUpdated(NvComputer *computer)
{
    if (!m_TimeoutTimer->isActive()) {
        return;
    }
    if (matchComputer(computer) && isOnline(computer)) {
        m_ComputerManager->stopPollingAsync();
        m_TimeoutTimer->stop();
        emit computerFound(computer);
    }
}

bool ComputerSeeker::matchComputer(NvComputer *computer) const
{
    QString value = m_ComputerName.toLower();

    // §REVIEW-1215 R046：name／uuid 會在電腦寫鎖下被 renameHost／update 更換，先複製再比對
    QString name;
    QString uuid;
    {
        QReadLocker lock(&computer->lock);
        name = computer->name;
        uuid = computer->uuid;
    }
    if (name.toLower() == value || uuid.toLower() == value) {
        return true;
    }

    const auto uniqueAddresses = computer->uniqueAddresses();
    for (const NvAddress& addr : uniqueAddresses) {
        if (addr.address().toLower() == value || addr.toString().toLower() == value) {
            return true;
        }
    }

    return false;
}

bool ComputerSeeker::isOnline(NvComputer *computer) const
{
    // §REVIEW-1215 R046：state 由輪詢／PendingAddTask 在寫鎖下更新，讀取也要拿讀鎖
    QReadLocker lock(&computer->lock);
    return computer->state == NvComputer::CS_ONLINE;
}

void ComputerSeeker::onTimeout()
{
    m_TimeoutTimer->stop();
    m_ComputerManager->stopPollingAsync();
    emit errorTimeout();
}
