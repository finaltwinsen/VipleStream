#include "nvcomputer.h"
#include "launchconnectretry.h"
#include "hosthttprules.h"
#include "pinnedcert.h"
#include <Limelight.h>

#include <QDebug>
#include <QReadLocker>
#include <QUuid>
#include <QtNetwork/QNetworkReply>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>
#include <QXmlStreamReader>
#include <QSslKey>
#include <QImageReader>
#include <QtEndian>
#include <QNetworkProxy>

#define FAST_FAIL_TIMEOUT_MS 2000
#define REQUEST_TIMEOUT_MS 5000
#define LAUNCH_TIMEOUT_MS 120000
#define RESUME_TIMEOUT_MS 30000
#define QUIT_TIMEOUT_MS 30000

NvHTTP::NvHTTP(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert, QNetworkAccessManager* nam) :
    m_Nam(nam ? nam : new QNetworkAccessManager(this)),
    m_ServerCert(serverCert)
{
    m_BaseUrlHttp.setScheme("http");
    m_BaseUrlHttps.setScheme("https");

    setAddress(address);
    setHttpsPort(httpsPort);

    // Never use a proxy server
    QNetworkProxy noProxy(QNetworkProxy::NoProxy);
    m_Nam->setProxy(noProxy);
}

NvHTTP::NvHTTP(NvComputer* computer, QNetworkAccessManager* nam) :
    m_Nam(nam ? nam : new QNetworkAccessManager(this))
{
    NvAddress address;
    uint16_t httpsPort = 0;
    QSslCertificate serverCert;
    {
        // §REVIEW-1215 R047：輪詢執行緒會拿寫鎖替換這些欄位，要在同一次讀鎖內複製再初始化
        QReadLocker lock(&computer->lock);
        address = computer->activeAddress;
        httpsPort = computer->activeHttpsPort;
        serverCert = computer->serverCert;
    }
    m_ServerCert = serverCert;
    m_BaseUrlHttp.setScheme("http");
    m_BaseUrlHttps.setScheme("https");

    setAddress(address);
    setHttpsPort(httpsPort);

    // Never use a proxy server
    QNetworkProxy noProxy(QNetworkProxy::NoProxy);
    m_Nam->setProxy(noProxy);
}

void NvHTTP::setServerCert(QSslCertificate serverCert)
{
    m_ServerCert = serverCert;
}

void NvHTTP::setAddress(NvAddress address)
{
    Q_ASSERT(!address.isNull());

    m_Address = address;

    m_BaseUrlHttp.setHost(address.address());
    m_BaseUrlHttps.setHost(address.address());

    m_BaseUrlHttp.setPort(address.port());
}

void NvHTTP::setHttpsPort(uint16_t port)
{
    m_BaseUrlHttps.setPort(port);
}

NvAddress NvHTTP::address()
{
    return m_Address;
}

bool NvHTTP::matchesPinnedCert(const QSslCertificate& pinned, const QSslCertificate& peer)
{
    if (pinned.isNull() || peer.isNull()) {
        return false;
    }
    if (pinned == peer) {
        return true;
    }
    const QByteArray pinnedDer = pinned.toDer();
    const QByteArray peerDer = peer.toDer();
    return PinnedCert::matches(reinterpret_cast<const unsigned char*>(pinnedDer.constData()), static_cast<long>(pinnedDer.size()),
                               reinterpret_cast<const unsigned char*>(peerDer.constData()), static_cast<long>(peerDer.size()));
}

bool NvHTTP::acceptablePairingCert(const QSslCertificate& pinned, const QSslCertificate& answered)
{
    const QByteArray pinnedDer = pinned.toDer();
    const QByteArray answeredDer = answered.toDer();
    return PinnedCert::acceptableForPairing(reinterpret_cast<const unsigned char*>(pinnedDer.constData()), static_cast<long>(pinnedDer.size()),
                                            reinterpret_cast<const unsigned char*>(answeredDer.constData()), static_cast<long>(answeredDer.size()));
}

QSslCertificate NvHTTP::serverCert()
{
    return m_ServerCert;
}

uint16_t NvHTTP::httpPort()
{
    return m_BaseUrlHttp.port();
}

uint16_t NvHTTP::httpsPort()
{
    return m_BaseUrlHttps.port();
}

QVector<int>
NvHTTP::parseQuad(QString quad)
{
    QVector<int> ret;

    // Return an empty vector for old GFE versions
    // that were missing GfeVersion.
    if (quad.isEmpty()) {
        return ret;
    }

    QStringList parts = quad.split(".");
    ret.reserve(parts.length());
    for (int i = 0; i < parts.length(); i++)
    {
        ret.append(parts.at(i).toInt());
    }

    return ret;
}

int
NvHTTP::getCurrentGame(QString serverInfo)
{
    // GFE 2.8 started keeping currentgame set to the last game played. As a result, it no longer
    // has the semantics that its name would indicate. To contain the effects of this change as much
    // as possible, we'll force the current game to zero if the server isn't in a streaming session.
    QString serverState = getXmlString(serverInfo, "state");
    if (serverState != nullptr && serverState.endsWith("_SERVER_BUSY"))
    {
        return getXmlString(serverInfo, "currentgame").toInt();
    }
    else
    {
        return 0;
    }
}

QString
NvHTTP::getServerInfo(NvLogLevel logLevel, bool fastFail)
{
    QString serverInfo;

    // Check if we have a pinned cert and HTTPS port for this host yet
    if (!m_ServerCert.isNull() && httpsPort() != 0)
    {
        try
        {
            // Always try HTTPS first, since it properly reports
            // pairing status (and a few other attributes).
            serverInfo = openConnectionToString(m_BaseUrlHttps,
                                                "serverinfo",
                                                nullptr,
                                                fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                                logLevel);
            // Throws if the request failed
            verifyResponseStatus(serverInfo);
        }
        catch (const GfeHttpResponseException& e)
        {
            // §REVIEW-1223 U1：憑證不符代表這個位址不是配對過的那一台，不再退回明文 HTTP（上游 moonlight-qt b9dd054b）。
            // 只有釘選的那一台自己回 401（配對紀錄被刪了）才用明文確認狀態
            if (e.getStatusCode() == 401 && !isCertMismatch(e))
            {
                serverInfo = openConnectionToString(m_BaseUrlHttp,
                                                    "serverinfo",
                                                    nullptr,
                                                    fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                                    logLevel);
                verifyResponseStatus(serverInfo);
            }
            else
            {
                // Rethrow real errors
                throw e;
            }
        }
    }
    else
    {
        // Only use HTTP prior to pairing or fetching HTTPS port
        serverInfo = openConnectionToString(m_BaseUrlHttp,
                                            "serverinfo",
                                            nullptr,
                                            fastFail ? FAST_FAIL_TIMEOUT_MS : REQUEST_TIMEOUT_MS,
                                            logLevel);
        verifyResponseStatus(serverInfo);

        // Populate the HTTPS port
        uint16_t httpsPort = getXmlString(serverInfo, "HttpsPort").toUShort();
        if (httpsPort == 0) {
            httpsPort = DEFAULT_HTTPS_PORT;
        }
        setHttpsPort(httpsPort);

        // If we just needed to determine the HTTPS port, we'll try again over
        // HTTPS now that we have the port number
        if (!m_ServerCert.isNull()) {
            return getServerInfo(logLevel, fastFail);
        }
    }

    return serverInfo;
}

void
NvHTTP::startApp(QString verb,
                 bool isGfe,
                 int appId,
                 PSTREAM_CONFIGURATION streamConfig,
                 bool sops,
                 bool localAudio,
                 int gamepadMask,
                 bool persistGameControllersOnDisconnect,
                 QString& rtspSessionUrl,
                 bool takeover,
                 const QString& extraQuery,
                 QString* launchResponse)
{
    int riKeyId;

    memcpy(&riKeyId, streamConfig->remoteInputAesIv, sizeof(riKeyId));
    riKeyId = qFromBigEndian(riKeyId);

    const QString arguments =
                                   "appid="+QString::number(appId)+
                                   "&mode="+QString::number(streamConfig->width)+"x"+
                                   QString::number(streamConfig->height)+"x"+
                                   // Using an FPS value over 60 causes SOPS to default to 720p60,
                                   // so force it to 0 to ensure the correct resolution is set. We
                                   // used to use 60 here but that locked the frame rate to 60 FPS
                                   // on GFE 3.20.3. We don't need this hack for Sunshine.
                                   QString::number((streamConfig->fps > 60 && isGfe) ? 0 : streamConfig->fps)+
                                   "&additionalStates=1&sops="+QString::number(sops ? 1 : 0)+
                                   "&rikey="+QByteArray(streamConfig->remoteInputAesKey, sizeof(streamConfig->remoteInputAesKey)).toHex()+
                                   "&rikeyid="+QString::number(riKeyId)+
                                   ((streamConfig->supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) ?
                                       "&hdrMode=1&clientHdrCapVersion=0&clientHdrCapSupportedFlagsInUint32=0&clientHdrCapMetaDataId=NV_STATIC_METADATA_TYPE_1&clientHdrCapDisplayData=0x0x0x0x0x0x0x0x0x0x0" :
                                        "")+
                                   "&localAudioPlayMode="+QString::number(localAudio ? 1 : 0)+
                                   "&surroundAudioInfo="+QString::number(SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(streamConfig->audioConfiguration))+
                                   "&remoteControllersBitmap="+QString::number(gamepadMask)+
                                   "&gcmap="+QString::number(gamepadMask)+
                                   "&gcpersist="+QString::number(persistGameControllersOnDisconnect ? 1 : 0)+
                                   // §M.2: send takeover=1 when user confirmed session takeover
                                   (takeover ? "&takeover=1" : "")+
                                   LiGetLaunchUrlQueryParameters()+
                                   extraQuery;

    // §LAUNCH-CONNECT-RETRY（LD-020）：TLS 交握還沒完成就失敗＝請求還沒送出去，可以安全重送
    QString response;
    for (int attempt = 0; ; attempt++) {
        try {
            response = openConnectionToString(m_BaseUrlHttps, verb, arguments, LAUNCH_TIMEOUT_MS);
            break;
        } catch (const QtNetworkReplyException& e) {
            const QNetworkReply::NetworkError err = e.getError();
            LaunchConnectRetry::Failure failure;
            failure.tlsUp = m_LastTlsUp;
            failure.connectionError = err == QNetworkReply::UnknownNetworkError ||
                                      err == QNetworkReply::ConnectionRefusedError ||
                                      err == QNetworkReply::RemoteHostClosedError ||
                                      err == QNetworkReply::TemporaryNetworkFailureError ||
                                      err == QNetworkReply::NetworkSessionFailedError;
            failure.elapsedMs = m_LastElapsedMs;
            const int delayMs = LaunchConnectRetry::nextDelayMs(attempt, failure);
            if (delayMs < 0 || QCoreApplication::closingDown()) {
                throw;
            }
            qWarning() << "[VIPLE-HTTP]" << verb << "failed before the connection was up (error" << static_cast<int>(err)
                       << "after" << failure.elapsedMs << "ms) - retry" << attempt + 1 << "of"
                       << LaunchConnectRetry::kMaxRetries << "in" << delayMs << "ms";
            // 等的途中程式要結束就不再送（結果 1），免得主機在使用者離開之後才開 app
            QEventLoop wait;
            connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, &wait, [&wait]() { wait.exit(1); });
            QTimer::singleShot(delayMs, &wait, &QEventLoop::quit);
            if (wait.exec(QEventLoop::ExcludeUserInputEvents) != 0) {
                throw;
            }
        }
    }

    // §REVIEW-1215 R047：不修——launch 回應照舊整包寫進 log：驗測與問題回報要靠它看 host 回了什麼（裡面的位址由 LogRedactor 遮）
    qInfo() << "Launch response:" << response;

    // Throws if the request failed
    verifyResponseStatus(response);

    rtspSessionUrl = getXmlString(response, "sessionUrl0");
    if (launchResponse != nullptr) {
        *launchResponse = response;
    }
}

void
NvHTTP::quitApp()
{
    QString response =
            openConnectionToString(m_BaseUrlHttps,
                                   "cancel",
                                   nullptr,
                                   QUIT_TIMEOUT_MS);

    qInfo() << "Quit response:" << response;

    // Throws if the request failed
    verifyResponseStatus(response);

    // Newer GFE versions will just return success even if quitting fails
    // if we're not the original requester.
    if (getCurrentGame(getServerInfo(NvHTTP::NVLL_ERROR)) != 0) {
        // Generate a synthetic GfeResponseException letting the caller know
        // that they can't kill someone else's stream.
        throw GfeHttpResponseException(599, "");
    }
}

QVector<NvDisplayMode>
NvHTTP::getDisplayModeList(QString serverInfo)
{
    QXmlStreamReader xmlReader(serverInfo);
    QVector<NvDisplayMode> modes;

    while (!xmlReader.atEnd()) {
        while (xmlReader.readNextStartElement()) {
            auto name = xmlReader.name();
            if (name == QString("DisplayMode")) {
                modes.append(NvDisplayMode());
            }
            // §REVIEW-1111：子標籤出現在容器標籤之前（壞掉的代理、別的伺服器）時 last() 會寫到空容器之外，
            // 整個程式跟著輪詢執行緒一起當掉。容器是空的就不處理這個標籤（下面 getAppList 同）。
            else if (name == QString("Width") && !modes.isEmpty()) {
                modes.last().width = xmlReader.readElementText().toInt();
            }
            else if (name == QString("Height") && !modes.isEmpty()) {
                modes.last().height = xmlReader.readElementText().toInt();
            }
            else if (name == QString("RefreshRate") && !modes.isEmpty()) {
                modes.last().refreshRate = xmlReader.readElementText().toInt();
            }
        }
    }

    return modes;
}

// §MP-ADV 解析伺服器廣告的 <NetworkInterface> 元素。
// 結構與 getDisplayModeList 完全相同：每遇到 <NetworkInterface>
// 開頭就 append 新元素，後續子元素填入欄位。舊版伺服器不含此
// 元素時回傳空 vector，客戶端 fallback 到既有 localAddress 等。
QVector<NvNetworkInterface>
NvHTTP::getNetworkInterfaceList(QString serverInfo)
{
    QXmlStreamReader xmlReader(serverInfo);
    QVector<NvNetworkInterface> ifaces;

    while (!xmlReader.atEnd()) {
        while (xmlReader.readNextStartElement()) {
            auto name = xmlReader.name();
            if (name == QString("NetworkInterface")) {
                if (ifaces.size() >= 32) {
                    return ifaces;  // §REVIEW-1111（第二輪）：清單來自網路，設上限
                }
                ifaces.append(NvNetworkInterface());
            }
            else if (name == QString("Address") && !ifaces.isEmpty()) {
                ifaces.last().address = xmlReader.readElementText();
            }
            else if (name == QString("Name") && !ifaces.isEmpty()) {
                ifaces.last().name = xmlReader.readElementText();
            }
            else if (name == QString("Type") && !ifaces.isEmpty()) {
                ifaces.last().type = xmlReader.readElementText();
            }
        }
    }

    return ifaces;
}

QVector<NvApp>
NvHTTP::getAppList(bool vr)
{
    // VipleStream 2.0 §VR M1b V5（§D.12）：vr=1 時 host 在標準清單之外加上 VR 專用 app（例：SteamVR Home）
    QString appxml = openConnectionToString(m_BaseUrlHttps,
                                            "applist",
                                            vr ? "vr=1" : nullptr,
                                            REQUEST_TIMEOUT_MS,
                                            NvLogLevel::NVLL_ERROR);
    verifyResponseStatus(appxml);

    QXmlStreamReader xmlReader(appxml);
    QVector<NvApp> apps;
    while (!xmlReader.atEnd()) {
        while (xmlReader.readNextStartElement()) {
            auto name = xmlReader.name();
            if (name == QString("App")) {
                // We must have a valid app before advancing to the next one
                if (!apps.isEmpty() && !apps.last().isInitialized()) {
                    qWarning() << "Invalid applist XML";
                    throw std::runtime_error("Invalid applist XML");
                }
                apps.append(NvApp());
            }
            else if (name == QString("AppTitle") && !apps.isEmpty()) {
                apps.last().name = xmlReader.readElementText();
            }
            else if (name == QString("ID") && !apps.isEmpty()) {
                apps.last().id = xmlReader.readElementText().toInt();
            }
            else if (name == QString("IsHdrSupported") && !apps.isEmpty()) {
                apps.last().hdrSupported = xmlReader.readElementText() == "1";
            }
            else if (name == QString("IsAppCollectorGame") && !apps.isEmpty()) {
                apps.last().isAppCollectorGame = xmlReader.readElementText() == "1";
            }
            // VipleStream H Phase 2: provenance + Steam metadata tags
            // emitted by our Sunshine fork. Upstream GFE never sends
            // these so the else-if chain naturally ignores them on
            // non-VipleStream hosts; older Moonlight builds will also
            // ignore these tags silently (unknown XML elements fall
            // through the while loop).
            else if (name == QString("Source") && !apps.isEmpty()) {
                apps.last().source = xmlReader.readElementText();
            }
            else if (name == QString("SteamAppId") && !apps.isEmpty()) {
                apps.last().steamAppId = xmlReader.readElementText();
            }
            else if (name == QString("SteamOwners") && !apps.isEmpty()) {
                apps.last().steamOwners = xmlReader.readElementText();
            }
            else if (name == QString("LastPlayed") && !apps.isEmpty()) {
                apps.last().lastPlayed = xmlReader.readElementText().toLongLong();
            }
            else if (name == QString("Playtime") && !apps.isEmpty()) {
                apps.last().playtimeMinutes = xmlReader.readElementText().toLongLong();
            }
            // VipleStream 2.0 §VR-LAUNCHER：VR app 標記（vr 類 app 與 Steam VR 遊戲）
            else if (name == QString("IsVr") && !apps.isEmpty()) {
                apps.last().isVr = xmlReader.readElementText() == "1";
            }
            // §VR-UNIFY：<VrKind>only|optional。沒有這個元素就留 Unset（舊 server：IsVr 在使用端當成 optional）。
            // 認不得的值也留 Unset，並把文字讀掉，避免後面的標籤被這個元素吃掉。
            else if (name == QString("VrKind") && !apps.isEmpty()) {
                const QString kind = xmlReader.readElementText();
                if (kind == QLatin1String("only")) {
                    apps.last().vrKind = NvApp::Kind::Only;
                } else if (kind == QLatin1String("optional")) {
                    apps.last().vrKind = NvApp::Kind::Optional;
                }
            }
        }
    }

    // §REVIEW-1223 U1（上游 06b52b96）：最後一個 app 不完整、或格式中途就壞掉時整份不採用，留著原本的清單。
    // 只看 NotWellFormedError：Qt 6.4 讀到正常文件的結尾也會回 PrematureEndOfDocumentError（上游 14fddddf）
    if (xmlReader.error() == QXmlStreamReader::NotWellFormedError ||
            (!apps.isEmpty() && !apps.last().isInitialized())) {
        qWarning() << "Invalid applist XML";
        throw std::runtime_error("Invalid applist XML");
    }

    return apps;
}

void
NvHTTP::verifyResponseStatus(QString xml)
{
    QXmlStreamReader xmlReader(xml);

    while (xmlReader.readNextStartElement())
    {
        if (xmlReader.name() == QString("root"))
        {
            // Status code can be 0xFFFFFFFF in some rare cases on GFE 3.20.3, and
            // QString::toInt() will fail in that case, so use QString::toUInt()
            // and cast the result to an int instead.
            int statusCode = (int)xmlReader.attributes().value("status_code").toUInt();
            if (statusCode == 200)
            {
                // Successful
                return;
            }
            else
            {
                QString statusMessage = xmlReader.attributes().value("status_message").toString();
                if (statusCode != 401) {
                    // 401 is expected for unpaired PCs when we fetch serverinfo over HTTPS
                    qWarning() << "Request failed:" << statusCode << statusMessage;
                }
                if (statusCode == -1 && statusMessage == "Invalid") {
                    // Special case handling an audio capture error which GFE doesn't
                    // provide any useful status message for.
                    statusCode = 418;
                    statusMessage = tr("Missing audio capture device. Reinstalling GeForce Experience should resolve this error.");
                }
                throw GfeHttpResponseException(statusCode, statusMessage);
            }
        }
    }

    throw GfeHttpResponseException(-1, "Malformed XML (missing root element)");
}

QImage
NvHTTP::getBoxArt(int appId)
{
    QNetworkReply* reply = openConnection(m_BaseUrlHttps,
                                          "appasset",
                                          "appid="+QString::number(appId)+
                                          "&AssetType=2&AssetIdx=0",
                                          REQUEST_TIMEOUT_MS,
                                          NvLogLevel::NVLL_VERBOSE);
    // §REVIEW-1127 qt_ui #16：回應沒有大小上限、整個解碼。正常封面通常 < 1 MB；超過 16 MiB 就不解，
    // 解碼的配置上限也從 Qt 預設的 256 MB 降到 64 MB
    static constexpr qint64 kMaxBoxArtBytes = 16ll * 1024 * 1024;
    QImage image;
    if (reply->bytesAvailable() <= kMaxBoxArtBytes) {
        QImageReader reader(reply);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        reader.setAllocationLimit(64);
#endif
        image = reader.read();
    }
    else {
        qWarning() << "[VIPLE-BOXART] appasset response too large:" << reply->bytesAvailable() << "bytes, app" << appId;
    }
    delete reply;

    return image;
}

QByteArray
NvHTTP::getXmlStringFromHex(QString xml,
                            QString tagName)
{
    QString str = getXmlString(xml, tagName);
    if (str == nullptr)
    {
        return nullptr;
    }

    return QByteArray::fromHex(str.toUtf8());
}

QString
NvHTTP::getXmlString(QString xml,
                     QString tagName)
{
    QXmlStreamReader xmlReader(xml);

    while (!xmlReader.atEnd())
    {
        if (xmlReader.readNext() != QXmlStreamReader::StartElement)
        {
            continue;
        }

        if (xmlReader.name() == tagName)
        {
            return xmlReader.readElementText();
        }
    }

    return nullptr;
}

QStringList
NvHTTP::getXmlStringList(QString xml,
                         QString tagName)
{
    QStringList out;
    QXmlStreamReader xmlReader(xml);
    while (!xmlReader.atEnd()) {
        if (xmlReader.readNext() == QXmlStreamReader::StartElement && xmlReader.name() == tagName) {
            out.append(xmlReader.readElementText());
        }
    }
    return out;
}

void NvHTTP::handleSslErrors(QNetworkReply* reply, const QList<QSslError>& errors)
{
    bool ignoreErrors = true;

    if (m_ServerCert.isNull()) {
        // We should never make an HTTPS request without a cert
        Q_ASSERT(!m_ServerCert.isNull());
        return;
    }

    for (const QSslError& error : errors) {
        if (m_ServerCert != error.certificate()) {
            ignoreErrors = false;
            break;
        }
    }

    if (ignoreErrors) {
        reply->ignoreSslErrors(errors);
        return;
    }

    // §REVIEW-1223 U1：主機用同一把金鑰重發自簽憑證時不必重新配對（上游 moonlight-qt d75f0a6d）
    const QList<QSslCertificate> peerChain = reply->sslConfiguration().peerCertificateChain();
    if (peerChain.size() != 1) {
        return;
    }
    const QSslCertificate peer = peerChain.first();
    for (const QSslError& error : errors) {
        if (error.certificate() != peer) {
            return;
        }
    }
    if (matchesPinnedCert(m_ServerCert, peer)) {
        reply->ignoreSslErrors(errors);
    }
}

QString
NvHTTP::openConnectionToString(QUrl baseUrl,
                               QString command,
                               QString arguments,
                               int timeoutMs,
                               NvLogLevel logLevel)
{
    QNetworkReply* reply = openConnection(baseUrl, command, arguments, timeoutMs, logLevel);
    QString ret;

    QTextStream stream(reply);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    stream.setEncoding(QStringConverter::Utf8);
#else
    stream.setCodec("UTF-8");
#endif

    ret = stream.readAll();
    delete reply;

    return ret;
}

QByteArray
NvHTTP::openConnectionToBytes(QUrl baseUrl,
                              QString command,
                              QString arguments,
                              int timeoutMs,
                              NvLogLevel logLevel)
{
    QNetworkReply* reply = openConnection(baseUrl, command, arguments, timeoutMs, logLevel);
    const QByteArray ret = reply->readAll();
    delete reply;
    return ret;
}

QNetworkReply*
NvHTTP::openConnection(QUrl baseUrl,
                       QString command,
                       QString arguments,
                       int timeoutMs,
                       NvLogLevel logLevel)
{
    // Port must be set
    Q_ASSERT(baseUrl.port(0) != 0);

    // Build a URL for the request
    QUrl url(baseUrl);
    url.setPath("/" + command);

    // Use a common UID for Moonlight clients to allow them to quit
    // games for each other (otherwise GFE gets screwed up and it requires
    // manual intervention to solve).
    url.setQuery("uniqueid=0123456789ABCDEF&uuid=" +
                 QUuid::createUuid().toRfc4122().toHex() +
                 ((arguments != nullptr) ? ("&" + arguments) : ""));

    QNetworkRequest request(url);
    HostHttp::applyRules(request);

    // Add our client certificate
    // §REVIEW-1223 U1：系統的 CA 要留著（規則見 pinnedcert.h）。配對之後換成 CA 憑證的主機（自己設定憑證的 Sunshine）用主機名稱
    // 連線時由 CA 驗證；其餘的對端都會有 sslErrors，由 handleSslErrors() 比對釘選憑證
    // §REVIEW-1224 S3-8：只有 HTTPS 用得到，明文請求不帶
    if (url.scheme() == QLatin1String("https")) {
        request.setSslConfiguration(IdentityManager::get()->getSslConfig());
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // Disable HTTP/2 (GFE 3.22 doesn't like it) and Qt 6 enables it by default
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
#endif

#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    // Use fine-grained idle timeouts to avoid calling QNetworkAccessManager::clearAccessCache(),
    // which tears down the NAM's global thread each time. We must not keep persistent connections
    // or GFE will puke.
    request.setAttribute(QNetworkRequest::ConnectionCacheExpiryTimeoutSecondsAttribute, 0);
#endif

    auto sslErrorsConnection = connect(m_Nam, &QNetworkAccessManager::sslErrors, this, &NvHTTP::handleSslErrors);
    QElapsedTimer elapsed;
    elapsed.start();
    m_LastTlsUp = false;
    m_LastElapsedMs = 0;
    QNetworkReply* reply = m_Nam->get(request);
    // §LAUNCH-CONNECT-RETRY：ConnectionEncryptedAttribute 只說明網址是不是 https，看不出交握有沒有完成；要聽 encrypted()。
    // 每個請求都是新連線（上面把閒置連線保留時間設成 0），所以沒有收到就是交握沒完成
    const auto encryptedConn = connect(reply, &QNetworkReply::encrypted, reply, [this]() { m_LastTlsUp = true; });

    // §REVIEW-1213 M5：回應大小上限。原本整包讀完才檢查（封面 16 MiB 的檢查也在讀完之後），未配對的 HTTP serverinfo
    // （含 mDNS 自動找到的對端）或 120 秒逾時的 launch 都可以被灌任意大的資料吃光記憶體。收到的量（或宣告的
    // Content-Length）一超過就中止；最大的正常回應是封面與縮圖（已各自限 16 MiB）
    static constexpr qint64 kMaxResponseBytes = 16ll * 1024 * 1024;
    const qint64 maxResponseBytes = url.scheme() == QLatin1String("https") ? kMaxResponseBytes : kMaxUnverifiedResponseBytes;
    bool tooLarge = false;
    auto abortIfTooLarge = [reply, &tooLarge, maxResponseBytes](qint64 received) {
        if (!tooLarge && received > maxResponseBytes) {
            tooLarge = true;
            reply->abort();
        }
    };
    const auto sizeConn1 = connect(reply, &QNetworkReply::metaDataChanged, reply, [reply, abortIfTooLarge]() {
        const QVariant len = reply->header(QNetworkRequest::ContentLengthHeader);
        if (len.isValid()) {
            abortIfTooLarge(len.toLongLong());
        }
    });
    const auto sizeConn2 = connect(reply, &QNetworkReply::downloadProgress, reply, [abortIfTooLarge](qint64 received, qint64) {
        abortIfTooLarge(received);
    });

    // Run the request with a timeout if requested
    QEventLoop loop;
    connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, &loop, &QEventLoop::quit);
    // §REVIEW-1223 U1（上游 74173b26）：不修——上游另外限制 5 秒內要把請求送出去。經 VPN 或 relay 的連線，TLS 交握本來就可能
    // 超過 5 秒，改了會讓現在連得上的變成逾時；主機不在線上時，串流前的檢查與重試已經先擋下來
    if (timeoutMs) {
        QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    }
    if (logLevel >= NvLogLevel::NVLL_VERBOSE) {
        // §REVIEW-1215 R047：不修——請求網址照舊連 query 一起寫：驗測要靠它看 /launch、/resume 帶了哪些參數；
        // 帶帳號或路徑的請求由呼叫端改用 NVLL_ERROR 不印。裡面的金鑰欄位（rikey、rikeyid 與 /pair 的握手資料）上傳前由
        // LogRedactor 換掉（§LOG-KEYFIELD）；網址要是多帶新的機密欄位，那份清單要跟著加。
        qInfo() << "Executing request:" << url.toString();
    }
    loop.exec(QEventLoop::ExcludeUserInputEvents);

    // 沒完成就中止。事件迴圈有兩個出口會讓請求停在未完成：逾時計時器，以及 aboutToQuit（App 正在結束）——
    // 訊息不能只寫「逾時」，否則結束 App 時的中止會被讀成網路問題
    if (!reply->isFinished())
    {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            // §REVIEW-1224 S4-4：呼叫端用 NVLL_ERROR 就是不要 query 進 log（帳號、資料夾路徑），這一行也一樣
            qWarning() << "Aborting unfinished request (timed out or app quitting) for"
                       << (logLevel >= NvLogLevel::NVLL_VERBOSE ? url.toString() : url.toString(QUrl::RemoveQuery));
        }
        reply->abort();
    }

#if QT_VERSION < QT_VERSION_CHECK(6, 3, 0)
    // If we couldn't use fine-grained connection idle timeouts, kill them all now
    m_Nam->clearAccessCache();
#endif
    disconnect(sslErrorsConnection);
    // 兩個 lambda 捕捉了區域變數 tooLarge 的參照，回傳 reply 之前先斷開
    disconnect(sizeConn1);
    disconnect(sizeConn2);
    disconnect(encryptedConn);
    m_LastElapsedMs = elapsed.elapsed();

    if (tooLarge) {
        // §REVIEW-1213 M5：不要當成逾時回報
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            qWarning() << "[VIPLE-HTTP]" << command << "response larger than" << maxResponseBytes << "bytes - aborted";
        }
        QtNetworkReplyException exception(QNetworkReply::UnknownContentError, "Response too large");
        delete reply;
        throw exception;
    }

    // Handle error
    if (reply->error() != QNetworkReply::NoError)
    {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            // §HTTP-ERRSTR（LD-020）：UnknownNetworkError 涵蓋太多種底層錯誤（主機不可達、連線被重設……），
            // 只有列舉值定不出原因；後面補上 HTTP 狀態與是否已建立加密連線。前半句維持原樣
            QDebug warn = qWarning();
            warn << command << "request failed with error:" << reply->error()
                 << "[VIPLE-HTTP] httpStatus:" << reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()
                 << "encrypted:" << reply->attribute(QNetworkRequest::ConnectionEncryptedAttribute).toBool()
                 << "tlsUp:" << m_LastTlsUp << "ms:" << m_LastElapsedMs;
            // Qt 的說明文字在 HTTP 錯誤時會帶完整網址（含 query）。呼叫端用 NVLL_ERROR 就是不要網址進 log
            // （§REVIEW-1215 R047：媒體庫的資料夾路徑），所以只在本來就會印網址的 NVLL_VERBOSE 才附上；
            // /launch、/resume 是 NVLL_VERBOSE，金鑰欄位照舊由寫檔端與 LogRedactor 遮掉
            if (logLevel >= NvLogLevel::NVLL_VERBOSE) {
                warn << "detail:" << reply->errorString();
            }
        }

        if (reply->error() == QNetworkReply::SslHandshakeFailedError) {
            // §REVIEW-1223 U1：TLS 交握失敗＝對端不是釘選的那一台（呼叫端用 isCertMismatch() 和真的 401 分開）
            GfeHttpResponseException exception(401, kCertMismatchMessage);
            delete reply;
            throw exception;
        }
        else if (reply->error() == QNetworkReply::OperationCanceledError) {
            QtNetworkReplyException exception(QNetworkReply::TimeoutError, "Request timed out");
            delete reply;
            throw exception;
        }
        else {
            // §REVIEW-1224 S4-4：HTTP 錯誤的說明帶完整網址，而呼叫端會把例外文字寫進 log 或顯示出來；同樣拿掉 query
            QString detail = reply->errorString();
            if (logLevel < NvLogLevel::NVLL_VERBOSE) {
                detail.replace(url.toString(), url.toString(QUrl::RemoveQuery));
            }
            QtNetworkReplyException exception(reply->error(), detail);
            delete reply;
            throw exception;
        }
    }

    // §REVIEW-1224 S3-8：3xx 當成錯誤（hosthttprules.h）
    if (HostHttp::isRedirect(reply)) {
        if (logLevel >= NvLogLevel::NVLL_ERROR) {
            qWarning() << "[VIPLE-HTTP]" << command << "unexpected redirect, httpStatus:"
                       << reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        }
        delete reply;
        throw QtNetworkReplyException(QNetworkReply::UnknownContentError, "Unexpected redirect");
    }

    // §REVIEW-1223 U1：主機用同一把金鑰換了自簽憑證——記下新的，NvComputer 會跟著存檔（上游 moonlight-qt d75f0a6d）
    if (!m_ServerCert.isNull() && url.scheme() == QLatin1String("https")) {
        const QList<QSslCertificate> peerChain = reply->sslConfiguration().peerCertificateChain();
        if (peerChain.size() == 1 && peerChain.first() != m_ServerCert && matchesPinnedCert(m_ServerCert, peerChain.first())) {
            qInfo() << "[VIPLE-HTTP] host certificate was reissued with the same key - updating the pinned copy";
            m_ServerCert = peerChain.first();
        }
    }

    return reply;
}

// ── VipleStream H.4: Steam profile / account-switch client helpers ───────
//
// Both endpoints are HTTPS-only (server-side registered behind paired
// cert auth).  Vanilla Sunshine doesn't expose them — getSteamProfiles
// will throw a GfeHttpResponseException with status_code 503 in that
// case; AppView should catch and just hide the dropdown.

QList<SteamProfile>
NvHTTP::getSteamProfiles()
{
    QString xml = openConnectionToString(m_BaseUrlHttps,
                                         "steamprofiles",
                                         nullptr,
                                         REQUEST_TIMEOUT_MS,
                                         NvLogLevel::NVLL_ERROR);
    verifyResponseStatus(xml);

    const QString currentSteamId3 = getXmlString(xml, "current_user");

    QList<SteamProfile> result;
    QXmlStreamReader reader(xml);
    while (!reader.atEnd() && !reader.hasError()) {
        if (reader.readNext() != QXmlStreamReader::StartElement) continue;
        if (reader.name() != QStringLiteral("profile")) continue;

        SteamProfile p;
        // Walk children until matching </profile>
        while (!reader.atEnd()) {
            auto t = reader.readNext();
            if (t == QXmlStreamReader::EndElement &&
                reader.name() == QStringLiteral("profile")) {
                break;
            }
            if (t != QXmlStreamReader::StartElement) continue;
            const auto name = reader.name();
            const QString text = reader.readElementText();
            if      (name == QStringLiteral("steam_id3"))         p.steamId3 = text;
            else if (name == QStringLiteral("steam_id64"))        p.steamId64 = text;
            else if (name == QStringLiteral("account_name"))      p.accountName = text;
            else if (name == QStringLiteral("persona_name"))      p.personaName = text;
            else if (name == QStringLiteral("remember_password")) p.rememberPassword = (text == "1");
            else if (name == QStringLiteral("most_recent"))       p.mostRecent = (text == "1");
            else if (name == QStringLiteral("last_login"))        p.lastLogin = text.toLongLong();
        }
        p.current = (!p.steamId3.isEmpty() && p.steamId3 == currentSteamId3);
        if (!p.steamId3.isEmpty()) {
            result.append(p);
        }
    }
    return result;
}

// VipleStream H.4 (v1.2.119): both helpers parse the same XML schema
// emitted by serialize_steam_switch_task() on the server. Single
// timeout for both since each request returns within milliseconds —
// the long wait happens server-side on a background thread.
static const int kSwitchEndpointTimeoutMs = 5000;

static NvHTTP::SteamSwitchStatus parseSteamSwitchXml(const QString &xml)
{
    NvHTTP::SteamSwitchStatus s;
    s.taskId           = NvHTTP::getXmlString(xml, "task_id");
    s.state            = NvHTTP::getXmlString(xml, "state");
    s.message          = NvHTTP::getXmlString(xml, "message");
    s.error            = NvHTTP::getXmlString(xml, "error");
    s.accountName      = NvHTTP::getXmlString(xml, "account_name");
    s.personaName      = NvHTTP::getXmlString(xml, "persona_name");
    s.currentUserAfter = NvHTTP::getXmlString(xml, "current_user_after");
    s.httpStatus       = NvHTTP::getXmlString(xml, "http_status").toInt();
    bool ok = false;
    qint64 elapsed = NvHTTP::getXmlString(xml, "elapsed_ms").toLongLong(&ok);
    s.elapsedMs = ok ? elapsed : -1;
    qint64 finished = NvHTTP::getXmlString(xml, "finished_ms").toLongLong(&ok);
    s.finishedMs = ok ? finished : -1;
    return s;
}

NvHTTP::SteamSwitchStatus
NvHTTP::startSteamSwitch(QString accountName)
{
    const QString args = QStringLiteral("account=") + QUrl::toPercentEncoding(accountName);
    QString xml = openConnectionToString(m_BaseUrlHttps,
                                         "steamswitch",
                                         args,
                                         kSwitchEndpointTimeoutMs,
                                         // §REVIEW-1215 R047：account 帳號在 query 裡，不要以 VERBOSE 記錄請求
                                         NvLogLevel::NVLL_ERROR);
    verifyResponseStatus(xml);
    return parseSteamSwitchXml(xml);
}

NvHTTP::SteamSwitchStatus
NvHTTP::pollSteamSwitchStatus(QString taskId)
{
    const QString args = QStringLiteral("id=") + QUrl::toPercentEncoding(taskId);
    QString xml = openConnectionToString(m_BaseUrlHttps,
                                         "steamswitch/status",
                                         args,
                                         kSwitchEndpointTimeoutMs,
                                         NvLogLevel::NVLL_NONE);
    verifyResponseStatus(xml);
    return parseSteamSwitchXml(xml);
}

