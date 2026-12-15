#include "boxartmanager.h"
#include "../path.h"

#include <QDateTime>
#include <QImageReader>
#include <QImageWriter>

// §REVIEW-1127 qt_ui #3：失敗後多久內不再重試同一張封面
static constexpr qint64 kBoxArtRetryAfterFailMs = 60 * 1000;

// §REVIEW-1104：uniqueid 來自 serverinfo，只允許 hex 與連字號，否則會被當成路徑走出 boxart
static bool isSafeBoxArtUuid(const QString& uuid)
{
    if (uuid.isEmpty()) {
        return false;
    }
    for (int i = 0; i < uuid.size(); i++) {
        const QChar ch = uuid.at(i);
        if (ch == QLatin1Char('-')) {
            continue;
        }
        const ushort u = ch.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F'))) {
            return false;
        }
    }
    return true;
}

// §REVIEW-1104：cleanPath 後必須是 boxart 的直接子目錄；canonical 若解析到外面（symlink、..）就拒絕
static bool isInsideBoxArtRoot(const QDir& root, const QDir& child)
{
    const QString rootPath = QDir::cleanPath(root.absolutePath());
    const QString childPath = QDir::cleanPath(child.absolutePath());
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
    const QString prefix = rootPath + QLatin1Char('/');
    if (rootPath.isEmpty() || !childPath.startsWith(prefix, cs)) {
        return false;
    }
    const QString rest = childPath.mid(prefix.size());
    if (rest.isEmpty() || rest.contains(QLatin1Char('/')) || rest.contains(QLatin1Char('\\'))) {
        return false;
    }

    QString rootCanon = QDir::cleanPath(root.canonicalPath());
    QString childCanon = QDir::cleanPath(child.canonicalPath());
    if (rootCanon.startsWith(QLatin1String("//?/"))) {
        rootCanon = rootCanon.mid(4);
    }
    if (childCanon.startsWith(QLatin1String("//?/"))) {
        childCanon = childCanon.mid(4);
    }
    if (!rootCanon.isEmpty() && !childCanon.isEmpty()
            && !childCanon.startsWith(rootCanon + QLatin1Char('/'), cs)) {
        return false;
    }
    return true;
}

BoxArtManager::BoxArtManager(QObject *parent) :
    QObject(parent),
    m_BoxArtDir(Path::getBoxArtCacheDir()),
    m_ThreadPool(this)
{
    // 4 is a good balance between fast loading for large
    // app grids and not crushing GFE with tons of requests
    // and causing UI jank from constantly stalling to decode
    // new images.
    m_ThreadPool.setMaxThreadCount(4);
    if (!m_BoxArtDir.exists()) {
        m_BoxArtDir.mkpath(".");
    }
}

QString
BoxArtManager::getFilePathForBoxArt(const QString& uuid, int appId)
{
    QDir dir = m_BoxArtDir;

    // §REVIEW-1104：uuid 不合法或解析後不在 boxart 根目錄下，就不要建立或寫入封面
    if (!isSafeBoxArtUuid(uuid)) {
        return QString();
    }

    // Create the cache directory if it did not already exist
    if (!dir.exists(uuid)) {
        dir.mkdir(uuid);
    }

    // Change to this computer's box art cache folder
    if (!dir.cd(uuid) || !isInsideBoxArtRoot(m_BoxArtDir, dir)) {
        return QString();
    }

    // Try to open the cached file
    return dir.filePath(QString::number(appId) + ".png");
}

class NetworkBoxArtLoadTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    NetworkBoxArtLoadTask(BoxArtManager* boxArtManager, NvComputer* computer,
                          const BoxArtManager::BoxArtNetworkTarget& target, NvApp& app)
        : m_Bam(boxArtManager),
          m_Computer(computer),
          m_Target(target),
          m_App(app)
    {
        connect(this, &NetworkBoxArtLoadTask::boxArtFetchCompleted,
                boxArtManager, &BoxArtManager::handleBoxArtLoadComplete);
    }

signals:
    void boxArtFetchCompleted(NvComputer* computer, NvApp app, QUrl image);

private:
    void run()
    {
        QUrl image = m_Bam->loadBoxArtFromNetwork(m_Target, m_App.id);
        if (image.isEmpty()) {
            // Give it another shot if it fails once
            image = m_Bam->loadBoxArtFromNetwork(m_Target, m_App.id);
        }
        emit boxArtFetchCompleted(m_Computer, m_App, image);
    }

    BoxArtManager* m_Bam;
    NvComputer* m_Computer;   // 只當身分指標傳回，工作執行緒不解參考
    BoxArtManager::BoxArtNetworkTarget m_Target;
    NvApp m_App;
};

QUrl BoxArtManager::loadBoxArt(NvComputer* computer, NvApp& app)
{
    BoxArtNetworkTarget target;
    {
        QReadLocker lock(&computer->lock);
        target.uuid = computer->uuid;
        target.address = computer->activeAddress;
        target.httpsPort = computer->activeHttpsPort;
        target.serverCert = computer->serverCert;
    }

    // Try to open the cached file if it exists and contains data
    const QString cachePath = getFilePathForBoxArt(target.uuid, app.id);
    QFile cacheFile(cachePath);
    // §REVIEW-1215 R046：不修——快取命中時不解碼驗證：這裡是 GUI 執行緒（AppModel::data），每次讀封面都解一次 PNG 會讓清單捲動卡頓；
    // 殘缺檔的來源已由下面「先寫暫存檔再改名」擋掉
    if (!cachePath.isEmpty() && cacheFile.exists() && cacheFile.size() > 0) {
        return QUrl::fromLocalFile(cacheFile.fileName());
    }

    // §REVIEW-1127 qt_ui #3：已經在下載、或 60 秒內剛失敗過，就不再開一個工作
    const QString key = boxArtKey(computer, app.id);
    if (m_InFlight.contains(key)) {
        return QUrl("qrc:/res/no_app_image.png");
    }
    auto failIt = m_FailedAtMs.find(key);
    if (failIt != m_FailedAtMs.end()) {
        if (QDateTime::currentMSecsSinceEpoch() - failIt.value() < kBoxArtRetryAfterFailMs) {
            return QUrl("qrc:/res/no_app_image.png");
        }
        m_FailedAtMs.erase(failIt);
    }
    m_InFlight.insert(key);

    // If we get here, we need to fetch asynchronously.
    // Kick off a worker on our thread pool to do just that.
    NetworkBoxArtLoadTask* netLoadTask = new NetworkBoxArtLoadTask(this, computer, target, app);
    m_ThreadPool.start(netLoadTask);

    // Return the placeholder then we can notify the caller
    // later when the real image is ready.
    return QUrl("qrc:/res/no_app_image.png");
}

void BoxArtManager::deleteBoxArt(NvComputer* computer)
{
    // §REVIEW-1215 R046：uuid 是隱式共享 QString，與 update／rename 同時讀也有競爭，先拿讀鎖複製
    QString uuid;
    {
        QReadLocker lock(&computer->lock);
        uuid = computer->uuid;
    }
    // §REVIEW-1104：uuid 含 .. 或絕對路徑時，刪主機會把 boxart 以外的目錄整棵刪掉
    if (!isSafeBoxArtUuid(uuid)) {
        return;
    }

    QDir dir(Path::getBoxArtCacheDir());
    const QDir root = dir;

    // Delete everything in this computer's box art directory
    if (dir.cd(uuid) && isInsideBoxArtRoot(root, dir)) {
        dir.removeRecursively();
    }
}

QString BoxArtManager::boxArtKey(NvComputer* computer, int appId)
{
    // §REVIEW-1127 qt_ui #3：只用指標的值、不解參照——完成的 slot 回來時主機可能已經被刪掉。
    // 指標被新主機重用時最多讓那台的封面晚一輪（進行中的工作結束就解除，失敗的記錄 60 秒過期）
    return QString::number(reinterpret_cast<quintptr>(computer), 16) + QLatin1Char('/') + QString::number(appId);
}

void BoxArtManager::handleBoxArtLoadComplete(NvComputer* computer, NvApp app, QUrl image)
{
    // §REVIEW-1127 qt_ui #3：工作結束，解除進行中；失敗就記時刻，60 秒內不重試
    const QString key = boxArtKey(computer, app.id);
    m_InFlight.remove(key);
    if (image.isEmpty()) {
        m_FailedAtMs.insert(key, QDateTime::currentMSecsSinceEpoch());
    }
    else {
        m_FailedAtMs.remove(key);
    }

    if (!image.isEmpty()) {
        emit boxArtLoadComplete(computer, app, image);
    }
}

QUrl BoxArtManager::loadBoxArtFromNetwork(const BoxArtNetworkTarget& target, int appId)
{
    // §REVIEW-1215 R046：改用主執行緒在讀鎖下複製的連線參數建 NvHTTP，不跨執行緒讀 NvComputer 欄位
    if (target.address.isNull()) {
        return QUrl();
    }
    NvHTTP http(target.address, target.httpsPort, target.serverCert);

    const QString cachePath = getFilePathForBoxArt(target.uuid, appId);
    if (cachePath.isEmpty()) {
        return QUrl();
    }
    QImage image;
    try {
        image = http.getBoxArt(appId);
    } catch (...) {}

    // Cache the box art on disk if it loaded
    if (!image.isNull()) {
        // §REVIEW-1215 R046：先寫 .tmp 再改名，避免中斷時留下殘缺 PNG 被當成有效快取。
        // 副檔名是 .tmp，格式要明講（QImage::save 靠副檔名猜格式，猜不到就存不了）；
        // QFile::rename 不覆寫既有檔，舊的（例如以前留下的 0 位元組檔）先拿掉
        const QString tmpPath = cachePath + QStringLiteral(".tmp");
        if (image.save(tmpPath, "PNG")) {
            QFile::remove(cachePath);
            if (QFile::rename(tmpPath, cachePath)) {
                return QUrl::fromLocalFile(cachePath);
            }
            QFile::remove(tmpPath);
        }
        else {
            // A failed save() may leave a zero byte file. Make sure that's removed.
            QFile::remove(tmpPath);
        }
    }

    return QUrl();
}

#include "boxartmanager.moc"
