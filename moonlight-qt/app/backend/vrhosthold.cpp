#include "vrhosthold.h"

#include "nvhttp.h"

#include "SDL_compat.h"

#include <QMutex>
#include <QMutexLocker>

#include <atomic>
#include <exception>

namespace {
QMutex s_Mu;
// 第一次用到才建構（那時 QGuiApplication 已經在）：裡面的 QSslCertificate 一建構就會去找 TLS 後端。做成檔案層級的全域變數
// 會在 main 之前就找，那時找不到外掛（AppImage 每次啟動都印 No TLS backend is available），也早於 main.cpp 選後端。
VrHostHold::Target& targetState()
{
    static VrHostHold::Target s_Target;
    return s_Target;
}
std::atomic<bool> s_ChildMode{false};
std::atomic<bool> s_ShellChild{false};
}  // namespace

namespace VrHostHold {

Status parse(const QString& xml)
{
    Status s;
    try {
        NvHTTP::verifyResponseStatus(xml);
    }
    catch (const std::exception&) {
        return s;
    }
    const QString state = NvHTTP::getXmlString(xml, QStringLiteral("state")).trimmed();
    if (state == QLatin1String("none")) {
        s.state = State::None;
    }
    else if (state == QLatin1String("waiting")) {
        s.state = State::Waiting;
    }
    else if (state == QLatin1String("ready")) {
        s.state = State::Ready;
    }
    else {
        return s;  // 沒有 <state> 或不認得的值：當成查不到
    }
    s.appId = NvHTTP::getXmlString(xml, QStringLiteral("appid")).trimmed().toInt();
    s.steamAppId = NvHTTP::getXmlString(xml, QStringLiteral("steamappid")).trimmed();
    s.appName = NvHTTP::getXmlString(xml, QStringLiteral("appname")).trimmed();
    s.task = NvHTTP::getXmlString(xml, QStringLiteral("task")).trimmed();
    bool ok = false;
    const int sec = NvHTTP::getXmlString(xml, QStringLiteral("seconds")).trimmed().toInt(&ok);
    s.seconds = ok ? sec : -1;
    s.noDialog = NvHTTP::getXmlString(xml, QStringLiteral("nodialog")).trimmed() == QLatin1String("1");
    return s;
}

Status query(const Target& target, bool cancel, int timeoutMs)
{
    if (!target.valid()) {
        return Status();
    }
    try {
        NvHTTP http(target.address, target.httpsPort, target.serverCert);
        // uniqueid 由 openConnection 固定帶（所有 Moonlight client 共用的值）；主機依配對憑證認人
        const QString xml = http.openConnectionToString(http.httpsBaseUrl(), QStringLiteral("viplevrhold"),
                                                        cancel ? QStringLiteral("cancel=1") : QString(), timeoutMs,
                                                        NvHTTP::NVLL_NONE);
        return parse(xml);
    }
    catch (const std::exception& e) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] /viplevrhold%s failed: %s", cancel ? " (cancel)" : "", e.what());
    }
    catch (...) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HOLD] /viplevrhold%s failed", cancel ? " (cancel)" : "");
    }
    return Status();
}

const char* stateName(State s)
{
    switch (s) {
    case State::None:
        return "none";
    case State::Waiting:
        return "waiting";
    case State::Ready:
        return "ready";
    case State::Unknown:
        break;
    }
    return "unknown";
}

void setTarget(const NvAddress& address, quint16 httpsPort, const QSslCertificate& serverCert)
{
    QMutexLocker lock(&s_Mu);
    Target& state = targetState();
    state.address = address;
    state.httpsPort = httpsPort;
    state.serverCert = serverCert;
}

Target target()
{
    QMutexLocker lock(&s_Mu);
    return targetState();
}

void setChildMode(bool on)
{
    s_ChildMode.store(on, std::memory_order_release);
}

bool childMode()
{
    return s_ChildMode.load(std::memory_order_acquire);
}

void setShellChild(bool on)
{
    s_ShellChild.store(on, std::memory_order_release);
}

bool shellChild()
{
    return s_ShellChild.load(std::memory_order_acquire);
}

}  // namespace VrHostHold
