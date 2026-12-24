#pragma once

// §F9（VipleStream 2.0 M0 前置）：client updater 依「作業系統＋架構＋打包型態」
// 精確選 release asset。
//
// 舊規則（updater.cpp 舊版 selectAssetForPlatform）的問題：
//   - Windows：「含 Client、.zip 結尾、不含 linux」→ 會選到 -debug.zip（PDB 包），
//     或未來的 Windows arm64 zip；選到哪個取決於 GitHub 回傳 asset 的順序。
//   - Linux：「.AppImage 結尾且含 linux」→ arm64 client 會下載 x64 AppImage。
//
// 新規則：一律以完整檔名錨定比對（前綴、版號、架構、副檔名），並把
// 「這個 asset 是不是給本平台的」和「本平台能不能自己安裝」分開判斷：
//
//   平台（建置架構）       接受的檔名                                        動作
//   Windows x64            VipleStream-Client-X.Y.Z-windows-x64.zip          自動安裝
//   Linux x86_64 AppImage  VipleStream-Client-X.Y.Z-linux-x64.AppImage       自動安裝
//   Linux x86_64 .deb      VipleStream-Client-X.Y.Z-linux-x64.deb             自動安裝（執行檔在 /opt/viplestream/）
//   Linux x86_64 其他      VipleStream-Client-X.Y.Z-linux-x64.AppImage       只通知
//   Linux arm64            VipleStream-Client-X.Y.Z-linux-arm64.flatpak      只通知
//                          VipleStream-Client-X.Y.Z-linux-arm64.zip          只通知
//                          VipleStream-SteamFrame-X.Y.Z-linux-arm64.run       只通知（有 .run 就優先通知這個）
//                          （-unpublished、安裝腳本 .sh 不是這個規則的 asset）
//   其他架構／其他 OS                                                         不選
//
// 不看 GitHub assets 陣列的順序。多一段字（-evil-、-debug）或大小寫不同都對不上。
// §RELEASE-NAMES：2.0.417 以前的舊短檔名（VipleStream-Client-X.Y.Z.zip、VipleStream-SteamFrame-X.Y.Z.run）2.1.28 起
// 不再比對。這份規則只會用來裝比自己新的 release（planRelease 的 NotNewer 擋掉其餘），而 2.1.1 起的 release 只有上面
// 的檔名。已安裝的舊版 client 用的是它自己那一版的規則，不受影響。經過見 docs/building.md §3.1。
//
// 架構看的是「這支 binary 的建置架構」（QSysInfo::buildCpuArchitecture），
// 因為 asset 是要拿來覆蓋自己這支 binary 的：x64 build 在 arm64 上模擬執行
// （Windows on ARM、box64／FEX）時，該換上的仍是 x64 的 zip／AppImage，換成
// arm64 版反而會壞掉安裝目錄。currentCpuArchitecture 只拿來記 log、標示模擬。
//
// 另外，檔名裡的版號必須等於「這次 GET /releases/latest 實際抓到的 release
// 的 tag_name（去掉 v/V）」——不是 UI 啟動時看到、傳給 startUpdate 的版號，
// 兩者可能不同（程式常駐期間又發了新版；或 API 有 max-age 快取，比 HEAD 302
// 慢）。版號對齊擋的是 release 混進舊版 asset（v1.3.310 事故：release 叫
// 1.3.310、Client zip 是 1.3.308）：裝下去之後 AutoUpdateChecker 會一直說
// 「有新版」→ 無限更新迴圈；寧可不選，讓使用者走 release 頁面。抓到的 tag
// 若不比目前版號新（API 快取落後），planRelease 回 NotNewer，不去比 asset。
//
// 這支 header 只依賴 QtCore、沒有 Q_OBJECT、平台資訊與 release JSON 由呼叫端
// 傳入，所以離線測試可以直接 include、模擬各平台＋各種 release JSON 跑決策，
// 不必連網也不必建整個 client。平台偵測（detectPlatform）只讀 QSysInfo、
// /.flatpak-info、/proc/self/exe 是否在 /opt/viplestream/、以及 AppImage runtime
// 注入的 APPIMAGE——都是「偵測執行環境」，不是設定開關。

#include <QtGlobal>
#include <QString>
#include <QStringList>
#include <QRegularExpression>
#include <QSysInfo>
#include <QFileInfo>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonValue>
#include <QVector>

namespace UpdateAssetRules {

enum class Os { Windows, Linux, Android, Other };
enum class Arch { X64, Arm64, Other };
enum class Packaging { Plain, AppImage, Flatpak, Deb };

// 整個平台的更新方式（和這次 release 裡有哪些 asset 無關）
enum class InstallMode { AutoInstall, NotifyOnly, Unsupported };

// 單一 asset 對本平台的意義
enum class AssetAction { Skip, AutoInstall, NotifyOnly };

struct Platform {
    Os os = Os::Other;
    Arch arch = Arch::Other;       // 建置架構（asset 要覆蓋的就是這支 binary）
    Packaging packaging = Packaging::Plain;
    QString currentArch;  // QSysInfo 原始字串，只用於 log
    QString buildArch;
    bool emulated = false;         // 執行架構≠建置架構；只用於 log，不影響選擇
};

inline Arch normalizeArch(const QString& a)
{
    const QString s = a.trimmed().toLower();
    if (s == QLatin1String("x86_64") || s == QLatin1String("amd64") || s == QLatin1String("x64")) {
        return Arch::X64;
    }
    if (s == QLatin1String("arm64") || s == QLatin1String("aarch64")) {
        return Arch::Arm64;
    }
    return Arch::Other;
}

// arch 取建置架構：asset 是要覆蓋「自己這支 binary」的（見檔頭）。執行架構和
// 建置架構不一致（模擬器底下跑）只標 emulated 供 log，不因此判成不支援——
// x64 build 模擬跑在 arm64 上時，換上 x64 zip／AppImage 才是對的，舊規則也是
// 這樣做；arm64 build 則一定只會選到 arm64 asset，不會拿到 x64 的。
inline Platform makePlatform(Os os, const QString& currentArch, const QString& buildArch,
                             Packaging packaging)
{
    Platform p;
    p.os = os;
    p.currentArch = currentArch;
    p.buildArch = buildArch;
    p.packaging = packaging;
    p.arch = normalizeArch(buildArch);
    p.emulated = normalizeArch(currentArch) != p.arch;
    return p;
}

// §CLIENT-DEB：deb 的包裝把 AppImage 解到 /opt/viplestream，沒有 APPIMAGE。
// 不讀 QCoreApplication，這支 header 在 QApplication 之前、以及離線測試裡也能用。
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
inline bool linuxExeUnderDebPrefix()
{
    const auto under = [](const QString& path) {
        return path == QLatin1String("/opt/viplestream")
            || path.startsWith(QLatin1String("/opt/viplestream/"));
    };
    const QFileInfo exe(QStringLiteral("/proc/self/exe"));
    return under(exe.symLinkTarget()) || under(exe.canonicalFilePath());
}
#endif

inline Platform detectPlatform()
{
#if defined(Q_OS_WIN)
    const Os os = Os::Windows;
#elif defined(Q_OS_ANDROID)
    // Quest 版：Qt for Android 的 arm64 APK，跟手機版（moonlight-android）各自獨立。
    const Os os = Os::Android;
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    const Os os = Os::Linux;
#else
    const Os os = Os::Other;
#endif
    Packaging packaging = Packaging::Plain;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // Flatpak 沙箱一定有 /.flatpak-info（flatpak 官方的判斷方式）。
    // deb 要排在 APPIMAGE 前面：/opt 裡的 AppRun 不會設那個環境變數。
    if (QFileInfo::exists(QStringLiteral("/.flatpak-info"))) {
        packaging = Packaging::Flatpak;
    }
    else if (linuxExeUnderDebPrefix()) {
        packaging = Packaging::Deb;
    }
    else if (qEnvironmentVariableIsSet("APPIMAGE")) {
        packaging = Packaging::AppImage;
    }
#endif
    return makePlatform(os, QSysInfo::currentCpuArchitecture(),
                        QSysInfo::buildCpuArchitecture(), packaging);
}

inline InstallMode installMode(const Platform& p)
{
    if (p.os == Os::Windows && p.arch == Arch::X64) {
        return InstallMode::AutoInstall;
    }
    if (p.os == Os::Linux && p.arch == Arch::X64) {
        // AppImage 換的是 APPIMAGE 指到的檔。deb 裝在 /opt，交給 pkexec 的 helper。
        if (p.packaging == Packaging::AppImage || p.packaging == Packaging::Deb) {
            return InstallMode::AutoInstall;
        }
        return InstallMode::NotifyOnly;
    }
    if (p.os == Os::Linux && p.arch == Arch::Arm64) {
        return InstallMode::NotifyOnly;
    }
    if (p.os == Os::Android && p.arch == Arch::Arm64) {
        // Quest：下載後交給系統安裝程式，app 不會自己換檔。
        return InstallMode::AutoInstall;
    }
    return InstallMode::Unsupported;
}

// 判斷單一 asset 檔名。expectedVersion＝實際抓到的 release 的 tag（去掉 v/V），
// 由 planRelease 傳入；為空時不檢查版號（只給測試／log 用）。
// reason（可為 nullptr）填入跳過原因，供 log。
inline AssetAction classifyAsset(const QString& name, const Platform& p,
                                 const QString& expectedVersion, QString* reason = nullptr)
{
    // 精確比對：大小寫敏感、整串錨定。版號都是第 1 個捕捉，才跟下面「必須等於 release tag」同一條規則。
    static const QRegularExpression winX64(
        QStringLiteral("^VipleStream-Client-(\\d+\\.\\d+\\.\\d+)-windows-x64\\.zip$"));
    static const QRegularExpression linuxX64(
        QStringLiteral("^VipleStream-Client-(\\d+\\.\\d+\\.\\d+)-linux-x64\\.AppImage$"));
    // §CLIENT-DEB：deb 不收 AppImage。檔名裡多一段字（-evil-）不能靠寬鬆的前綴放行。
    static const QRegularExpression linuxX64Deb(
        QStringLiteral("^VipleStream-Client-(\\d+\\.\\d+\\.\\d+)-linux-x64\\.deb$"));
    static const QRegularExpression linuxArm64(
        QStringLiteral("^VipleStream-Client-(\\d+\\.\\d+\\.\\d+)-linux-arm64\\.(flatpak|zip)$"));
    // §FRAME-RUN：單一檔不叫 Client。
    static const QRegularExpression linuxArm64Run(
        QStringLiteral("^VipleStream-SteamFrame-(\\d+\\.\\d+\\.\\d+)-linux-arm64\\.run$"));
    // Quest（Android arm64）：獨立套件名稱的 APK，跟手機版 com.piinsta 並存。
    static const QRegularExpression androidQuestApk(
        QStringLiteral("^VipleStream-Quest-(\\d+\\.\\d+\\.\\d+)-android-arm64\\.apk$"));

    const QRegularExpression* patterns[2] = {nullptr, nullptr};
    AssetAction action = AssetAction::Skip;
    if (p.os == Os::Windows && p.arch == Arch::X64) {
        patterns[0] = &winX64;
        action = AssetAction::AutoInstall;
    }
    else if (p.os == Os::Linux && p.arch == Arch::X64) {
        if (p.packaging == Packaging::Deb) {
            patterns[0] = &linuxX64Deb;
            action = AssetAction::AutoInstall;
        }
        else {
            patterns[0] = &linuxX64;
            action = p.packaging == Packaging::AppImage ? AssetAction::AutoInstall
                                                        : AssetAction::NotifyOnly;
        }
    }
    else if (p.os == Os::Linux && p.arch == Arch::Arm64) {
        patterns[0] = &linuxArm64;
        patterns[1] = &linuxArm64Run;
        action = AssetAction::NotifyOnly;
    }
    else if (p.os == Os::Android && p.arch == Arch::Arm64) {
        // Quest 只有這一個 asset；跟手機版的 VipleStream-Android-* 不同檔名。
        patterns[0] = &androidQuestApk;
        action = AssetAction::AutoInstall;
    }
    else {
        if (reason) *reason = QStringLiteral("platform not supported");
        return AssetAction::Skip;
    }

    QRegularExpressionMatch m;
    for (const QRegularExpression* re : patterns) {
        if (re != nullptr && !m.hasMatch()) {
            m = re->match(name);
        }
    }
    if (!m.hasMatch()) {
        if (reason) *reason = QStringLiteral("name does not match this platform");
        return AssetAction::Skip;
    }
    if (!expectedVersion.isEmpty() && m.captured(1) != expectedVersion) {
        if (reason) {
            *reason = QStringLiteral("version %1 != release %2").arg(m.captured(1), expectedVersion);
        }
        return AssetAction::Skip;
    }
    return action;
}

// 從 asset 名單挑一個。回傳 index（-1 表示沒有），outAction 填動作。
// 優先序：自動安裝 > Linux arm64 的 .run（§FRAME-RUN）> 符合打包型態的只通知
// （Flatpak 優先 .flatpak，其餘優先 .zip）> 其他只通知。
// 等級相同時，取先出現的那一個。
inline int selectAsset(const QStringList& names, const Platform& p,
                       const QString& expectedVersion, AssetAction* outAction)
{
    int bestIndex = -1;
    int bestRank = 0;
    AssetAction bestAction = AssetAction::Skip;
    for (int i = 0; i < names.size(); i++) {
        const AssetAction a = classifyAsset(names.at(i), p, expectedVersion);
        int rank = 0;
        if (a == AssetAction::AutoInstall) {
            rank = 4;
        }
        else if (a == AssetAction::NotifyOnly) {
            // §FRAME-RUN：arm64 同時有 .run 與 .flatpak 時，通知要指向使用者下載的單一檔。
            // 沒有 .run 的 release 仍走下面的 flatpak／zip 順序。
            if (p.os == Os::Linux && p.arch == Arch::Arm64
                    && names.at(i).endsWith(QLatin1String(".run"))) {
                rank = 3;
            }
            else {
                const bool preferFlatpak = (p.packaging == Packaging::Flatpak);
                const bool isFlatpak = names.at(i).endsWith(QLatin1String(".flatpak"));
                rank = (isFlatpak == preferFlatpak) ? 2 : 1;
            }
        }
        if (rank > bestRank) {
            bestRank = rank;
            bestIndex = i;
            bestAction = a;
        }
    }
    if (outAction) *outAction = bestAction;
    return bestIndex;
}

// ── 版號工具：語意與 AutoUpdateChecker::parseStringToVersionQuad／compareVersion
//    一致（只接受「數字.數字[.數字…]」、缺的位數視為 0），兩邊判斷「比較新」
//    的標準才不會分岔。

// 去掉 GitHub tag 開頭的 v/V（v1.5.276 → 1.5.276）
inline QString versionFromTag(const QString& tag)
{
    QString v = tag.trimmed();
    if (v.startsWith(QLatin1Char('v')) || v.startsWith(QLatin1Char('V'))) {
        v = v.mid(1);
    }
    return v;
}

inline bool parseVersion(const QString& s, QVector<int>* out)
{
    out->clear();
    const QStringList parts = s.split(QLatin1Char('.'));
    if (parts.size() < 2) {
        return false;
    }
    for (const QString& c : parts) {
        bool ok = false;
        const int v = c.toInt(&ok);
        if (!ok || v < 0) {
            out->clear();
            return false;
        }
        out->append(v);
    }
    return true;
}

// a<b → -1、a==b → 0、a>b → 1
inline int compareVersions(const QVector<int>& a, const QVector<int>& b)
{
    const int n = qMax(a.size(), b.size());
    for (int i = 0; i < n; i++) {
        const int av = i < a.size() ? a.at(i) : 0;
        const int bv = i < b.size() ? b.at(i) : 0;
        if (av != bv) {
            return av < bv ? -1 : 1;
        }
    }
    return 0;
}

// ── §UPDATE-PROBE：Linux AppImage 更新前試跑新檔（updater.cpp 用 shell helper 跑 `--version`）。
//    這裡只做不碰 Qt 網路、不讀寫設定的判斷；helper 的結束碼與 updater.cpp 內嵌腳本一致：
//    0 成功、20 程式庫太舊／缺共享函式庫、21 版號不符、22 逾時、23 無法執行、其他＝失敗。

enum class AppImageProbeOutcome {
    Ok,
    LibrariesTooOld,
    VersionMismatch,
    Timeout,
    NotExecutable,
    Failed,
};

struct AppImageProbeVerdict {
    AppImageProbeOutcome outcome = AppImageProbeOutcome::Failed;
    QString detail;             // 輸出重點，放進 log（例如 GLIBC_2.43 not found）
    QString reportedVersion;    // 新檔 `--version` 印出的版號；沒印就是空的
    // 記住「這一版在這台機器跑不起來」讓自動更新不再重下載同一版（手動仍可試）。
    bool rememberAsUnrunnable = false;
};

inline const char* toString(AppImageProbeOutcome v)
{
    switch (v) {
    case AppImageProbeOutcome::Ok:              return "ok";
    case AppImageProbeOutcome::LibrariesTooOld: return "libraries-too-old";
    case AppImageProbeOutcome::VersionMismatch: return "version-mismatch";
    case AppImageProbeOutcome::Timeout:         return "timeout";
    case AppImageProbeOutcome::NotExecutable:   return "not-executable";
    default:                                    return "failed";
    }
}

// 新檔 `--version` 的輸出格式是「VipleStream <版號>」（見 cli/commandlineparser.cpp）。
inline bool parseAppImageVersionOutput(const QString& output, QString* version)
{
    if (version) {
        version->clear();
    }
    static const QString prefix = QStringLiteral("VipleStream ");
    const QStringList lines = output.split(QLatin1Char('\n'));
    for (QString line : lines) {
        if (line.endsWith(QLatin1Char('\r'))) {
            line.chop(1);
        }
        line = line.trimmed();
        if (!line.startsWith(prefix)) {
            continue;
        }
        const QString candidate = line.mid(prefix.size()).trimmed();
        QVector<int> parts;
        if (parseVersion(candidate, &parts)) {
            if (version) {
                *version = candidate;
            }
            return true;
        }
    }
    return false;
}

inline int probeDetailPriority(const QString& lower)
{
    if (lower.contains(QLatin1String("glibc_")) || lower.contains(QLatin1String("glibcxx_"))) {
        return 5;
    }
    if (lower.contains(QLatin1String("error while loading shared libraries"))
            || lower.contains(QLatin1String("cannot open shared object file"))
            || lower.contains(QLatin1String("symbol lookup error"))) {
        return 4;
    }
    if (lower.contains(QLatin1String("permission denied"))
            || lower.contains(QLatin1String("cannot execute"))
            || lower.contains(QLatin1String("exec format error"))
            || lower.contains(QLatin1String("not executable"))) {
        return 3;
    }
    if (lower.contains(QLatin1String("timed out"))
            || lower.contains(QLatin1String("timeout"))
            || lower.contains(QLatin1String("version mismatch"))
            || lower.contains(QLatin1String("failed"))
            || lower.contains(QLatin1String("error"))
            || lower.contains(QLatin1String("not found"))) {
        return 2;
    }
    return 1;
}

// 從 helper 與新檔的合併輸出挑一行重點。優先 GLIBC／GLIBCXX 版本錯誤，其次動態連結、
// 權限、逾時／其他錯誤；「Redirecting log output to …」是正常啟動的雜訊，跳過。
inline QString extractAppImageProbeDetail(const QString& output)
{
    QString best;
    int bestPriority = 0;
    const QStringList lines = output.split(QLatin1Char('\n'));
    for (QString line : lines) {
        if (line.endsWith(QLatin1Char('\r'))) {
            line.chop(1);
        }
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1String("Redirecting log output to "))) {
            continue;
        }
        const int priority = probeDetailPriority(line.toLower());
        if (priority > bestPriority) {
            bestPriority = priority;
            best = line;
        }
    }
    if (best.size() > 300) {
        best = best.left(297) + QStringLiteral("...");
    }
    return best;
}

inline AppImageProbeVerdict classifyAppImageProbe(int helperExitCode, bool processTimedOut,
                                                   const QString& output,
                                                   const QString& expectedVersion)
{
    AppImageProbeVerdict verdict;
    verdict.detail = extractAppImageProbeDetail(output);

    QString reported;
    const bool hasReported = parseAppImageVersionOutput(output, &reported);
    verdict.reportedVersion = reported;

    QString expected = expectedVersion.trimmed();
    if (expected.startsWith(QLatin1Char('v')) || expected.startsWith(QLatin1Char('V'))) {
        expected = expected.mid(1);
    }

    if (processTimedOut || helperExitCode == 22) {
        verdict.outcome = AppImageProbeOutcome::Timeout;
        return verdict;
    }

    const QString lowerOutput = output.toLower();
    const bool looksTooOld = lowerOutput.contains(QLatin1String("glibc_"))
            || lowerOutput.contains(QLatin1String("glibcxx_"))
            || lowerOutput.contains(QLatin1String("error while loading shared libraries"));
    if (helperExitCode == 20 || looksTooOld) {
        verdict.outcome = AppImageProbeOutcome::LibrariesTooOld;
        verdict.rememberAsUnrunnable = true;
        return verdict;
    }
    if (helperExitCode == 23) {
        verdict.outcome = AppImageProbeOutcome::NotExecutable;
        verdict.rememberAsUnrunnable = true;
        return verdict;
    }
    if (helperExitCode == 21 || (hasReported && reported != expected)
            || (helperExitCode == 0 && !hasReported)) {
        verdict.outcome = AppImageProbeOutcome::VersionMismatch;
        if (hasReported) {
            verdict.detail = QStringLiteral("reported VipleStream %1, expected %2")
                    .arg(reported, expected);
        }
        else if (verdict.detail.isEmpty()) {
            verdict.detail = QStringLiteral("no version output (expected %1)").arg(expected);
        }
        return verdict;
    }
    if (helperExitCode != 0) {
        verdict.outcome = AppImageProbeOutcome::Failed;
        return verdict;
    }
    verdict.outcome = AppImageProbeOutcome::Ok;
    verdict.detail.clear();
    return verdict;
}

// 自動檢查只在記住的那一版被擋下；使用者手動按更新不查這個，下一版也照常。
inline bool allowAutoInstallForVersion(const QString& unrunnableVersion, const QString& offeredVersion)
{
    const QString blocked = versionFromTag(unrunnableVersion.trimmed());
    const QString offered = versionFromTag(offeredVersion.trimmed());
    if (blocked.isEmpty() || offered.isEmpty()) {
        return true;
    }
    QVector<int> blockedParts;
    QVector<int> offeredParts;
    if (parseVersion(blocked, &blockedParts) && parseVersion(offered, &offeredParts)) {
        return compareVersions(blockedParts, offeredParts) != 0;
    }
    return blocked != offered;
}

// §UPDATE-PROBE：下載請求或試跑新檔還在進行時，startUpdate 不可重入（兩者都只有主執行緒讀寫）。
inline bool updateBusy(bool requestInFlight, bool probeInFlight)
{
    return requestInFlight || probeInFlight;
}

// ── Quest 更新下載檔的啟動清理（只是純函式，Updater::cleanupStaleDownloads 呼叫）。
//    下載檔約 85 MB，留在 app 的 files 目錄；啟動時刪掉：
//    ① 超過 maxAgeSecs（預設 1 天）；② 檔名帶的版號不高於目前版號（已裝過或更舊）。
//    檔名不是 VipleStream-Quest-X.Y.Z-android-arm64.apk 格式的只看年齡。
inline QString versionFromQuestApkName(const QString& fileName)
{
    const QString prefix = QStringLiteral("VipleStream-Quest-");
    const QString suffix = QStringLiteral("-android-arm64.apk");
    if (!fileName.startsWith(prefix) || !fileName.endsWith(suffix) ||
        fileName.size() <= prefix.size() + suffix.size()) {
        return QString();
    }
    return fileName.mid(prefix.size(), fileName.size() - prefix.size() - suffix.size());
}

inline bool shouldDeleteStaleDownload(const QString& fileName, qint64 ageSecs, const QString& currentVersion,
                                      qint64 maxAgeSecs = 24 * 60 * 60)
{
    if (ageSecs > maxAgeSecs) {
        return true;
    }
    QVector<int> fileVer, curVer;
    if (parseVersion(versionFromQuestApkName(fileName), &fileVer) && parseVersion(currentVersion, &curVer)) {
        return compareVersions(fileVer, curVer) <= 0;
    }
    return false;
}

// ── 整個 release 的決策：Updater 收到 GET /releases/latest 的 JSON 之後只呼叫這個。
//    放在這裡（而不是 Updater 裡）是為了讓離線測試直接餵 JSON，連
//    「expectedVersion 從哪裡來」也一起驗到。

enum class PlanResult {
    Ok,          // 選到 asset（action 為 AutoInstall 或 NotifyOnly）
    MissingTag,  // JSON 沒有 tag_name
    BadTag,      // tag 不是版號格式
    NotNewer,    // 抓到的 release 不比目前版號新（API 快取落後、release 被撤等）
    NoAssets,    // release 沒掛任何可下載的 asset
    NoMatch,     // 有 asset，但沒有本平台、且版號等於 tag 的那一個
};

struct ReleasePlan {
    PlanResult result = PlanResult::NoMatch;
    QString tagName;          // 原始 tag_name
    QString releaseVersion;   // tag 去掉 v/V；asset 版號必須等於它
    AssetAction action = AssetAction::Skip;
    QString assetName;
    QString assetUrl;
    QString assetSha256;      // §UPDATE-DIGEST：GitHub 回報的 sha256（小寫 hex）；沒有就是空的
    QStringList assetNames;   // 全部 asset 名稱，給 log
    QStringList skippedClient;  // 被跳過的 Client asset：「名稱 — 原因」，給 log
};

// currentVersion＝執行中的版號（main.cpp 以 VERSION_STR 設給
// QCoreApplication::applicationVersion）。解析不了時不擋 NotNewer，只靠
// 「asset 版號＝tag」這一道。
inline ReleasePlan planRelease(const QJsonObject& release, const Platform& p,
                               const QString& currentVersion)
{
    ReleasePlan plan;
    plan.tagName = release.value(QLatin1String("tag_name")).toString();
    if (plan.tagName.trimmed().isEmpty()) {
        plan.result = PlanResult::MissingTag;
        return plan;
    }
    plan.releaseVersion = versionFromTag(plan.tagName);

    QVector<int> rel;
    if (!parseVersion(plan.releaseVersion, &rel)) {
        plan.result = PlanResult::BadTag;
        return plan;
    }
    QVector<int> cur;
    if (parseVersion(currentVersion, &cur) && compareVersions(rel, cur) <= 0) {
        plan.result = PlanResult::NotNewer;
        return plan;
    }

    QStringList urls;
    QStringList digests;
    const QJsonArray assets = release.value(QLatin1String("assets")).toArray();
    for (const QJsonValue& v : assets) {
        const QJsonObject obj = v.toObject();
        const QString name = obj.value(QLatin1String("name")).toString();
        const QString dl   = obj.value(QLatin1String("browser_download_url")).toString();
        if (name.isEmpty() || dl.isEmpty()) continue;
        plan.assetNames.append(name);
        urls.append(dl);
        // "sha256:<hex>"（host 的自我更新讀的是同一個欄位）
        QString dg = obj.value(QLatin1String("digest")).toString().trimmed().toLower();
        digests.append(dg.startsWith(QLatin1String("sha256:")) && dg.size() == 7 + 64 ? dg.mid(7) : QString());
    }
    if (plan.assetNames.isEmpty()) {
        plan.result = PlanResult::NoAssets;
        return plan;
    }

    // 只收集 Client 與 Steam Frame .run 的跳過原因（Server／Android／安裝腳本記了是雜訊）
    for (const QString& name : plan.assetNames) {
        // §FRAME-RUN：Install-….sh 本來就不是這個平台的安裝包，跳過原因每版都會吵。
        // 對不上的 .run 要記，否則版號錯了會安靜地沒有通知。
        const bool client = name.startsWith(QLatin1String("VipleStream-Client-"));
        const bool frameRun = name.startsWith(QLatin1String("VipleStream-SteamFrame-"))
                && name.endsWith(QLatin1String(".run"));
        if (!client && !frameRun) continue;
        QString reason;
        if (classifyAsset(name, p, plan.releaseVersion, &reason) == AssetAction::Skip) {
            plan.skippedClient.append(name + QStringLiteral(" — ") + reason);
        }
    }

    const int idx = selectAsset(plan.assetNames, p, plan.releaseVersion, &plan.action);
    if (idx < 0) {
        plan.result = PlanResult::NoMatch;
        return plan;
    }
    plan.assetName = plan.assetNames.at(idx);
    plan.assetUrl  = urls.at(idx);
    plan.assetSha256 = digests.at(idx);
    plan.result    = PlanResult::Ok;
    return plan;
}

inline const char* toString(Os v)
{
    switch (v) {
    case Os::Windows: return "windows";
    case Os::Linux:   return "linux";
    case Os::Android: return "android";
    default:          return "other";
    }
}

inline const char* toString(Arch v)
{
    switch (v) {
    case Arch::X64:   return "x64";
    case Arch::Arm64: return "arm64";
    default:          return "other";
    }
}

inline const char* toString(Packaging v)
{
    switch (v) {
    case Packaging::AppImage: return "appimage";
    case Packaging::Flatpak:  return "flatpak";
    case Packaging::Deb:      return "deb";
    default:                  return "plain";
    }
}

inline const char* toString(InstallMode v)
{
    switch (v) {
    case InstallMode::AutoInstall: return "auto-install";
    case InstallMode::NotifyOnly:  return "notify-only";
    default:                       return "unsupported";
    }
}

inline const char* toString(AssetAction v)
{
    switch (v) {
    case AssetAction::AutoInstall: return "auto-install";
    case AssetAction::NotifyOnly:  return "notify-only";
    default:                       return "skip";
    }
}

inline const char* toString(PlanResult v)
{
    switch (v) {
    case PlanResult::Ok:         return "ok";
    case PlanResult::MissingTag: return "missing-tag";
    case PlanResult::BadTag:     return "bad-tag";
    case PlanResult::NotNewer:   return "not-newer";
    case PlanResult::NoAssets:   return "no-assets";
    default:                     return "no-match";
    }
}

// log 用的一行平台描述，例：linux/arm64 (cpu arm64, build arm64, flatpak)；
// 模擬執行時多一個 emulated，例：windows/x64 (cpu arm64, build x86_64, plain, emulated)
inline QString describe(const Platform& p)
{
    return QStringLiteral("%1/%2 (cpu %3, build %4, %5%6)")
        .arg(QLatin1String(toString(p.os)), QLatin1String(toString(p.arch)),
             p.currentArch, p.buildArch, QLatin1String(toString(p.packaging)),
             p.emulated ? QStringLiteral(", emulated") : QString());
}

// ============================================================
// §UPDATE-SUMS（2.1.29）：GitHub API 不能用時（未登入的查詢每個對外 IP 每小時 60 次；VPN 共用 IP 時常常被別人
// 用光而回 403）的備援。每個 release 附一個 VipleStream-X.Y.Z-SHA256SUMS.txt（sha256sum 格式：
// 「<64 個小寫十六進位>  <檔名>」，檔名前可有 '*'）。它走 github.com 的下載網址，不吃 API 配額。
// 版號來自不吃配額的 HEAD 通道（AutoUpdateChecker）。把它轉成跟 API 一樣形狀的 release JSON，
// 選檔規則（planRelease）與網址檢查、sha256 核對完全沿用；校驗檔裡沒有的檔不會被選到。
// ============================================================

inline bool isPlainVersion(const QString& v)
{
    static const QRegularExpression re(QStringLiteral("^\\d{1,5}\\.\\d{1,5}\\.\\d{1,5}$"));
    return re.match(v).hasMatch();
}

inline QString sha256SumsName(const QString& version)
{
    return QStringLiteral("VipleStream-%1-SHA256SUMS.txt").arg(version);
}

inline QString releaseDownloadUrl(const QString& version, const QString& assetName)
{
    return QStringLiteral("https://github.com/finaltwinsen/VipleStream/releases/download/v%1/%2").arg(version, assetName);
}

// sums 解析不出任何一行就回空物件（呼叫端當成失敗）。檔名只收 VipleStream- 開頭、不含路徑的名字；
// 同一個檔名出現兩次（內容不一致）整份不收。
inline QJsonObject releaseFromSha256Sums(const QString& version, const QByteArray& sums)
{
    if (!isPlainVersion(version) || sums.size() > 64 * 1024) {
        return {};
    }
    static const QRegularExpression line(QStringLiteral("^([0-9a-f]{64}) [ *](VipleStream-[A-Za-z0-9._+-]+)$"));
    QJsonArray assets;
    QStringList seen;
    for (QByteArray raw : sums.split('\n')) {
        if (raw.endsWith('\r')) {
            raw.chop(1);
        }
        if (raw.trimmed().isEmpty()) {
            continue;
        }
        const auto m = line.match(QString::fromLatin1(raw));
        if (!m.hasMatch() || m.captured(2).contains(QLatin1String(".."))) {
            continue;
        }
        const QString name = m.captured(2);
        if (seen.contains(name)) {
            return {};
        }
        seen.append(name);
        QJsonObject a;
        a.insert(QStringLiteral("name"), name);
        a.insert(QStringLiteral("browser_download_url"), releaseDownloadUrl(version, name));
        a.insert(QStringLiteral("digest"), QStringLiteral("sha256:") + m.captured(1));
        assets.append(a);
    }
    if (assets.isEmpty()) {
        return {};
    }
    QJsonObject release;
    release.insert(QStringLiteral("tag_name"), QStringLiteral("v") + version);
    release.insert(QStringLiteral("assets"), assets);
    return release;
}

} // namespace UpdateAssetRules
