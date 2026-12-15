// VipleStream §G.4 — on-demand FRUC ML model download.  See modelfetcher.h
// for the design rationale.

#include "modelfetcher.h"
#include "path.h"  // §SLIM 2026-05-23 — ensureRifeModelDir uses Path::getDataFilePath

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QTimer>

#include <SDL_log.h>

namespace {

// 60-second timeout.  11 MB * 8 bits / 60 s ≈ 1.5 Mbit/s minimum which is
// trivially achievable on any modern broadband; for slower users the
// timeout fires, retry kicks in, and the FRUC cascade skips the RIFE
// backends if retry also fails.  We don't want to hang stream init forever.
constexpr int FETCH_TIMEOUT_MS = 60000;

} // namespace

const ModelFetcher::ModelSpec* ModelFetcher::lookupSpec(const QString& filename)
{
    // §NO-DML（2026-12-14）：DirectML 補幀移除後只剩 RIFE 的 flownet.bin。原本的三個 .onnx
    // （fruc.onnx／fruc_fp16.onnx／fruc_ifrnet_s.onnx，assets-onnx-v2 的下載點不存在）一起拿掉。
    // 換模型時：同一個 commit 改網址與 sha256。
    static const ModelSpec MODEL_TABLE[] = {
        // §SLIM 2026-05-21 — RIFE 4.25-lite NCNN model.  flownet.bin
        // (11 MB) is the big half of the bundle; flownet.param (36 KB)
        // is small enough to keep shipping inside the zip.  Pulled from
        // the repo `raw` URL because the file is already committed to
        // main — no separate release-asset upload required.  Cached
        // at %LOCALAPPDATA%\VipleStream\fruc_models\rife-v4.25-lite\
        // flownet.bin; first NCNN/Native-RIFE backend init sees a
        // one-time ~3-5 s pause on broadband.
        {
            "rife-v4.25-lite/flownet.bin",
            "350a15e464bea5ad378e06c0fb43996e90a0d35653d5a6ef6bc980d832538fb7",
            11276252,
            "https://github.com/finaltwinsen/VipleStream/raw/main/moonlight-qt/app/rife_models/rife-v4.25-lite/flownet.bin"
        },
    };
    for (const auto& spec : MODEL_TABLE) {
        if (filename == QLatin1String(spec.filename)) {
            return &spec;
        }
    }
    return nullptr;
}

QString ModelFetcher::cacheDirPath()
{
    // %LOCALAPPDATA%\VipleStream\fruc_models on Windows; XDG-cache on
    // Linux; ~/Library/Caches on macOS.  AppLocalDataLocation maps to
    // %LOCALAPPDATA% on Windows (vs. CacheLocation which lives further
    // below %LOCALAPPDATA%\<org>\<app>\cache and is meant for ephemeral
    // data).  Models are downloaded once and reused across launches —
    // AppLocalDataLocation is the right bucket.
    QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.isEmpty()) {
        // Fallback: Qt default cache.  Should never trip on a normal
        // Windows install (AppLocalDataLocation always resolves).
        base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    }
    return QDir(base).absoluteFilePath(QStringLiteral("fruc_models"));
}

bool ModelFetcher::verifyOnDisk(const QString& path, const ModelSpec& spec)
{
    QFile f(path);
    if (!f.exists()) {
        return false;
    }
    if (f.size() != spec.sizeBytes) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] %s size mismatch: got %lld expected %lld",
                    spec.filename,
                    (long long)f.size(), (long long)spec.sizeBytes);
        return false;
    }
    if (!f.open(QIODevice::ReadOnly)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] %s open-for-hash failed: %s",
                    spec.filename, qPrintable(f.errorString()));
        return false;
    }
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    hasher.addData(&f);
    f.close();
    QString hex = QString::fromLatin1(hasher.result().toHex());
    if (hex.toLower() != QString::fromLatin1(spec.sha256).toLower()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] %s sha256 mismatch: got %s expected %s",
                    spec.filename, qPrintable(hex), spec.sha256);
        return false;
    }
    return true;
}

bool ModelFetcher::downloadOnce(const ModelSpec& spec, const QString& destPath)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MODELFETCH] downloading %s (%lld bytes) from %s",
                spec.filename, (long long)spec.sizeBytes, spec.url);

    QString partialPath = destPath + QStringLiteral(".partial");

    // Clean any prior partial — better to start fresh than try to resume
    // (HTTP range requests against GitHub release assets are supported,
    // but adds complexity for marginal benefit on an 11 MB file).
    QFile::remove(partialPath);

    QNetworkAccessManager nam;
    QNetworkRequest req((QUrl(QString::fromLatin1(spec.url))));
    // GitHub serves a 302 to the actual S3 download URL.
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    // Identify ourselves so 403s look less mysterious in repo traffic logs.
    req.setRawHeader("User-Agent", "VipleStream-ModelFetcher/1.0");

    QNetworkReply* reply = nam.get(req);
    QFile out(partialPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-MODELFETCH] cannot create %s: %s",
                     qPrintable(partialPath), qPrintable(out.errorString()));
        reply->deleteLater();
        return false;
    }

    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);

    QObject::connect(reply, &QNetworkReply::readyRead, [&]() {
        // Stream-write incoming bytes so we don't buffer the whole file in RAM.
        out.write(reply->readAll());
    });

    qint64 lastLogged = 0;
    QObject::connect(reply, &QNetworkReply::downloadProgress,
                     [&](qint64 received, qint64 total) {
        // Throttle progress log to once per ~2 MB so log isn't spammed.
        if (received - lastLogged >= 2 * 1024 * 1024 || (total > 0 && received == total)) {
            lastLogged = received;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-MODELFETCH] %s: %.1f / %.1f MB",
                        spec.filename,
                        received / 1024.0 / 1024.0,
                        total > 0 ? total / 1024.0 / 1024.0
                                  : spec.sizeBytes / 1024.0 / 1024.0);
        }
    });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, [&]() {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] %s: timeout after %d ms",
                    spec.filename, FETCH_TIMEOUT_MS);
        reply->abort();
    });
    timeout.start(FETCH_TIMEOUT_MS);

    // §REVIEW-1215 R060：已知道這裡阻塞巢狀事件圈；FRUC 首次初始化跑在 PacerRender 執行緒（非主執行緒），
    // 串流關閉時 Pacer::~Pacer 會 join 這條執行緒才釋放 renderer，Session／UI 事件在主執行緒，不會被這裡重入銷毀。
    loop.exec();

    // Drain any final bytes the readyRead handler missed.
    out.write(reply->readAll());
    out.close();

    bool ok = (reply->error() == QNetworkReply::NoError);
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] %s download error: %s",
                    spec.filename, qPrintable(reply->errorString()));
    }
    reply->deleteLater();

    if (!ok) {
        QFile::remove(partialPath);
        return false;
    }

    // Verify the .partial *before* renaming to final destPath.
    if (!verifyOnDisk(partialPath, spec)) {
        QFile::remove(partialPath);
        return false;
    }

    // Atomic-ish rename.  On Windows QFile::rename refuses to overwrite,
    // so remove the destination first.  Race-window between remove() and
    // rename() is irrelevant because we only one fetch per model per
    // process.
    if (QFile::exists(destPath)) {
        QFile::remove(destPath);
    }
    if (!QFile::rename(partialPath, destPath)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-MODELFETCH] %s rename .partial → final failed",
                     spec.filename);
        QFile::remove(partialPath);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MODELFETCH] %s downloaded + verified → %s",
                spec.filename, qPrintable(destPath));
    return true;
}

QString ModelFetcher::ensureModelPath(const QString& filename)
{
    const ModelSpec* spec = lookupSpec(filename);
    if (!spec) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MODELFETCH] unknown model '%s' — no spec table entry",
                    qPrintable(filename));
        return QString();
    }

    // Ensure cache dir exists.
    QString dir = cacheDirPath();
    if (!QDir().mkpath(dir)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-MODELFETCH] cannot create cache dir: %s",
                     qPrintable(dir));
        return QString();
    }
    QString destPath = QDir(dir).absoluteFilePath(filename);
    // §SLIM 2026-05-21 — spec filenames may carry a subdir prefix
    // (e.g. "rife-v4.25-lite/flownet.bin").  Ensure that subdir exists
    // before downloadOnce tries to open the .partial file in it.
    QString destParent = QFileInfo(destPath).absolutePath();
    if (destParent != dir && !QDir().mkpath(destParent)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-MODELFETCH] cannot create model subdir: %s",
                     qPrintable(destParent));
        return QString();
    }

    // Cache hit: file present + verified.
    if (verifyOnDisk(destPath, *spec)) {
        return destPath;
    }

    // Either missing, wrong size, or hash mismatch.  Remove any stale
    // copy and download (one retry on failure).
    QFile::remove(destPath);

    if (downloadOnce(*spec, destPath)) {
        return destPath;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MODELFETCH] %s first download failed, retrying once",
                spec->filename);
    if (downloadOnce(*spec, destPath)) {
        return destPath;
    }

    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MODELFETCH] %s unavailable after 2 attempts; "
                "RIFE-based FRUC backends are skipped this launch",
                spec->filename);
    return QString();
}

// §SLIM 2026-05-21 — RIFE model dir resolver.  See modelfetcher.h header
// comment for resolution order and rationale.  Promoted from ncnnfruc.cpp's
// anonymous namespace on 2026-05-23 so VkFrucRenderer can share the same
// lazy-fetch path (previously rife_native_vk.cpp went straight to
// modelDir+"/flownet.bin" via Path::getDataFilePath and failed on slim
// releases where flownet.bin only lives in cache after first fetch).
QString ensureRifeModelDir(const std::string& modelDir)
{
    QString modelSubdir = QString::fromStdString(modelDir);
    QString paramRel = modelSubdir + "/flownet.param";
    QString binRel   = modelSubdir + "/flownet.bin";

    // 1. Full bundle in data dir?
    //
    // §SLIM 2026-05-23 — Path::getDataFilePath() also returns Qt resource
    // paths (":/data/..." prefix) when the file is declared in app.qrc but
    // not present on disk.  rife_native_vk / ncnn::Net both call QFile::open
    // on the raw path which fails for Qt resource paths (the native loader
    // does not understand Qt's vfs), so treat ":/" results as "not on disk"
    // and fall through to lazy fetch.  Without this guard the helper falsely
    // claims the deploy dir has flownet.bin and the executor opens a
    // non-existent file (which is the exact bug §SLIM Phase 3 left behind
    // for the Vulkan path).
    QString dataParam = Path::getDataFilePath(paramRel);
    QString dataBin   = Path::getDataFilePath(binRel);
    bool paramOnDisk = !dataParam.isEmpty() && !dataParam.startsWith(QLatin1String(":/"));
    bool binOnDisk   = !dataBin.isEmpty()   && !dataBin.startsWith(QLatin1String(":/"));
    if (paramOnDisk && binOnDisk) {
        return QFileInfo(dataParam).absolutePath();
    }

    // 2. Hybrid path needs at minimum flownet.param somewhere on disk —
    // can't reconstruct that one over the network.
    if (!paramOnDisk) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-MODEL] flownet.param missing from data dir "
                    "(or only inside Qt resource bundle); RIFE-based FRUC "
                    "backends disabled this launch");
        return QString();
    }

    // Lazy fetch flownet.bin (no-op if already cached + SHA-256 matches).
    QString fetchedBin = ModelFetcher::ensureModelPath(binRel);
    if (fetchedBin.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-MODEL] flownet.bin lazy fetch failed; cascade "
                    "skips NCNN / Native-RIFE this launch (no network or hash "
                    "mismatch — see [VIPLE-MODELFETCH] log lines for cause)");
        return QString();
    }

    // Use the cache dir alongside the fetched .bin as the model dir, and
    // make sure flownet.param sits next to it (caller treats modelDir as
    // a self-contained bundle).
    QString cacheModelDir = QFileInfo(fetchedBin).absolutePath();
    QString cachedParam   = QDir(cacheModelDir).absoluteFilePath("flownet.param");
    if (!QFile::exists(cachedParam)) {
        if (!QFile::copy(dataParam, cachedParam)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-MODEL] failed to copy flownet.param into "
                        "cache (%s -> %s)",
                        qPrintable(dataParam), qPrintable(cachedParam));
            return QString();
        }
    }
    return cacheModelDir;
}
