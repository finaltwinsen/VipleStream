#include "tailscalehostpunch.h"

#include "nvhttp.h"
#include "tailscalepath.h"
#include "vrpreflightcheck.h"

#include "SDL_compat.h"

#include <QMutex>
#include <QMutexLocker>
#include <QThreadPool>

#include <atomic>
#include <exception>

namespace {

// 主機回應最多等多久。主機那一端是丟到背景做、馬上回，慢的只有中繼本身的往返
constexpr int kRequestTimeoutMs = 4000;

struct Target {
    NvAddress address;
    quint16 httpsPort = 0;
    QSslCertificate serverCert;
    // §REVIEW-1215 R048：unsupported 狀態綁在目標 generation 上，舊目標的 404 不會污染新目標。
    quint64 generation = 0;
    bool unsupported = false;
};

QMutex s_Mu;
#ifdef Q_OS_ANDROID
// 延後至 QGuiApplication 建立後再建構含 QSslCertificate 的全域狀態，避免載入 .so 時過早觸發 TLS backend 初始化
Target& targetState()
{
    static Target s_Target;
    return s_Target;
}
#else
Target s_Target;
Target& targetState()
{
    return s_Target;
}
#endif
std::atomic<bool> s_Busy{false};

void installPreflightHooks()
{
    static bool installed = false;
    if (installed) {
        return;
    }
    installed = true;

    VrPreflightPunchHooks hooks;
    hooks.start = [](const QString& host) {
        if (!TailscalePath::isTailscaleAddress(host)) {
            return false;
        }
        // 介面行程這時候沒有串流在跑（VR 串流是子行程，開之前這個監看就停了）
        TailscalePath::start(host);
        return true;
    };
    hooks.stop = []() { TailscalePath::stop(); };
    hooks.path = []() { return TailscalePath::pathState(); };
    hooks.hostPunch = [](const QString& host) { TailscaleHostPunch::request(host); };
    VrPreflightCheck::setPunchHooks(hooks);
}

}  // namespace

void TailscaleHostPunch::setTarget(const NvAddress& address, quint16 httpsPort, const QSslCertificate& serverCert)
{
    installPreflightHooks();
    QMutexLocker lock(&s_Mu);
    Target& state = targetState();
    if (state.address != address || state.httpsPort != httpsPort) {
        ++state.generation;
        state.unsupported = false;
    }
    else if (state.generation == 0) {
        ++state.generation;
    }
    state.address = address;
    state.httpsPort = httpsPort;
    state.serverCert = serverCert;
}

void TailscaleHostPunch::request(const QString& host)
{
    Target target;
    {
        QMutexLocker lock(&s_Mu);
        target = targetState();
        if (target.address.isNull() || target.httpsPort == 0 || target.serverCert.isNull() ||
                target.address.address() != host || target.unsupported) {
            return;
        }
    }
    bool expected = false;
    if (!s_Busy.compare_exchange_strong(expected, true)) {
        return;   // 上一個還在路上（中繼很慢的時候）：不排隊
    }

    QThreadPool::globalInstance()->start([target]() {
        try {
            NvHTTP http(target.address, target.httpsPort, target.serverCert);
            const QString response = http.openConnectionToString(http.httpsBaseUrl(), QStringLiteral("viple/tspunch"),
                                                                 QString(), kRequestTimeoutMs, NvHTTP::NVLL_NONE);
            NvHTTP::verifyResponseStatus(response);
            const QByteArray result = NvHTTP::getXmlString(response, QStringLiteral("Result")).toUtf8();
            const QByteArray path = NvHTTP::getXmlString(response, QStringLiteral("Path")).toUtf8();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TS-PATH] host punch requested -> %s (host sees: %s)",
                        result.isEmpty() ? "ok" : result.constData(), path.isEmpty() ? "?" : path.constData());
        } catch (const GfeHttpResponseException& e) {
            if (e.getStatusCode() == 404) {
                // §REVIEW-1215 R048：背景請求完成時，只有目標還是同一個 generation 才記 unsupported。
                {
                    QMutexLocker lock(&s_Mu);
                    Target& state = targetState();
                    if (state.generation == target.generation) {
                        state.unsupported = true;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TS-PATH] host punch: this host has no /viple/tspunch (older server) - only this end keeps trying");
                    }
                }
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TS-PATH] host punch failed: status %d %s",
                            e.getStatusCode(), e.what());
            }
        } catch (const std::exception& e) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TS-PATH] host punch failed: %s", e.what());
        } catch (...) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TS-PATH] host punch failed");
        }
        s_Busy.store(false);
    });
}
