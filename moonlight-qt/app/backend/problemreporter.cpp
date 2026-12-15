#include "problemreporter.h"

#include "cli/commandlineparser.h"
#include "logredactor.h"
#include "nvicd_pin.h"
#include "sfenv.h"
#include "settings/streamingpreferences.h"
#include "version_string.h"

#include <QClipboard>
#include <QDate>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QLocale>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QSysInfo>
#include <QTime>
#include <QUrl>
#include <QUrlQuery>

#if defined(Q_OS_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#elif defined(Q_OS_LINUX)
#include <dlfcn.h>
#include <cstddef>
#include <cstdint>
#include <vector>
#endif

namespace {

const char kIssueBaseUrl[] = "https://github.com/finaltwinsen/VipleStream/issues/new";

QString printableAscii(const QString& value, int maxLen)
{
    QString out;
    out.reserve(qMin(value.size(), maxLen));
    for (int i = 0; i < value.size() && out.size() < maxLen; ++i) {
        const ushort u = value.at(i).unicode();
        if (u >= 0x20 && u <= 0x7E) {
            out.append(QChar(u));
        }
    }
    return out.trimmed();
}

QStringList collectKnownSecrets()
{
    QStringList secrets;
    QSettings settings;
    int count = settings.beginReadArray(QStringLiteral("hostsbackup"));
    if (count == 0) {
        settings.endArray();
        count = settings.beginReadArray(QStringLiteral("hosts"));
    }
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        const QString name = settings.value(QStringLiteral("hostname")).toString().trimmed();
        if (!name.isEmpty()) {
            secrets.append(name);
        }
    }
    settings.endArray();

    const QString host = QSysInfo::machineHostName().trimmed();
    if (!host.isEmpty()) {
        secrets.append(host);
    }
    const QString userName = qEnvironmentVariable("USERNAME").trimmed();
    const QString user = qEnvironmentVariable("USER").trimmed();
    if (!userName.isEmpty()) {
        secrets.append(userName);
    }
    if (!user.isEmpty() && user.compare(userName, Qt::CaseInsensitive) != 0) {
        secrets.append(user);
    }
    const QString homeName = QDir::home().dirName().trimmed();
    if (!homeName.isEmpty() && homeName.compare(userName, Qt::CaseInsensitive) != 0 &&
            homeName.compare(user, Qt::CaseInsensitive) != 0) {
        secrets.append(homeName);
    }
    return secrets;
}

QString detectOsString()
{
    QString out = QSysInfo::prettyProductName().trimmed();
    if (out.isEmpty()) {
        out = QSysInfo::productType();
    }
    const QString arch = QSysInfo::currentCpuArchitecture().trimmed();
    if (!arch.isEmpty()) {
        out += QStringLiteral(" / ") + arch;
    }
#if !defined(Q_OS_WIN32)
    const QString kernel = QSysInfo::kernelVersion().trimmed();
    if (!kernel.isEmpty()) {
        out += QStringLiteral(" / kernel ") + kernel;
    }
#endif
    return out;
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
// §REVIEW-1213 U046#2：開問題回報對話框會為了讀 GPU 名稱而 vkCreateInstance／vkDestroyInstance。gamescope 的 PCVR／
// handback 路徑沒有 DISPLAY、跳過了 §CC1 的 NVIDIA ICD 釘住，這裡就會是第一次碰 NVIDIA ICD，重演 CC1（另一條執行緒在
// negotiate 空窗跳到 NULL，或 destroy 把 ICD dlclose 掉）。現在只有釘住做過（成功，或本機沒有 NVIDIA ICD）才走 Vulkan，
// 否則改讀 sysfs 的 PCI 廠商／裝置碼；Vulkan 路徑的每個 return 都 dlclose。
static bool vulkanGpuProbeSafe()
{
    const char* pin = vipleNvidiaIcdPinStatus();
    if (pin == nullptr) {
        return false;  // 沒做過釘住（例如沒有 DISPLAY 的 gamescope 路徑）
    }
    const QByteArray s(pin);
    return s.contains("not present") || s.contains("negotiate rc=0 ");
}

static QString sysfsGpuString()
{
    QString best;
    for (int i = 0; i < 8; ++i) {
        const QString base = QStringLiteral("/sys/class/drm/card%1/device/").arg(i);
        QFile vf(base + QStringLiteral("vendor"));
        QFile df(base + QStringLiteral("device"));
        if (!vf.open(QIODevice::ReadOnly) || !df.open(QIODevice::ReadOnly)) {
            continue;
        }
        bool okV = false, okD = false;
        const uint vendor = QString::fromLatin1(vf.read(16)).trimmed().toUInt(&okV, 16);
        const uint device = QString::fromLatin1(df.read(16)).trimmed().toUInt(&okD, 16);
        if (!okV || !okD) {
            continue;
        }
        QString name;
        switch (vendor) {
        case 0x10de: name = QStringLiteral("NVIDIA"); break;
        case 0x1002: name = QStringLiteral("AMD"); break;
        case 0x8086: name = QStringLiteral("Intel"); break;
        default: name = QStringLiteral("PCI %1").arg(vendor, 4, 16, QLatin1Char('0')); break;
        }
        name += QStringLiteral(" [%1:%2]").arg(vendor, 4, 16, QLatin1Char('0')).arg(device, 4, 16, QLatin1Char('0'));
        // 有獨顯（非 Intel）就優先
        if (best.isEmpty() || vendor != 0x8086) {
            best = name;
            if (vendor != 0x8086) {
                break;
            }
        }
    }
    return best.isEmpty() ? QStringLiteral("unknown") : best;
}
#endif

QString detectGpuString()
{
#if defined(Q_OS_WIN32)
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || factory == nullptr) {
        return QStringLiteral("unknown");
    }
    QString out;
    for (UINT i = 0; i < 16; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) != S_OK || adapter == nullptr) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc {};
        const bool software = SUCCEEDED(adapter->GetDesc1(&desc))
                              && (desc.Flags & static_cast<UINT>(DXGI_ADAPTER_FLAG_SOFTWARE)) != 0;
        if (!software) {
            out = printableAscii(QString::fromWCharArray(desc.Description), 80);
            LARGE_INTEGER umd {};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)) && umd.QuadPart != 0) {
                const QString drv = QStringLiteral("%1.%2.%3.%4")
                        .arg(HIWORD(umd.HighPart))
                        .arg(LOWORD(umd.HighPart))
                        .arg(HIWORD(umd.LowPart))
                        .arg(LOWORD(umd.LowPart));
                if (!out.isEmpty()) {
                    out += QStringLiteral(" (") + drv + QLatin1Char(')');
                }
            }
            adapter->Release();
            break;
        }
        adapter->Release();
    }
    factory->Release();
    return out.isEmpty() ? QStringLiteral("unknown") : out;
#elif defined(Q_OS_LINUX)
    // 與 sfenv.cpp 相同方式，執行期 dlopen Vulkan 讀取物理 GPU 名稱，不連 -lvulkan。
#if defined(Q_OS_ANDROID)
    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#else
    if (!vulkanGpuProbeSafe()) {
        return sysfsGpuString();  // §REVIEW-1213 U046#2
    }
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    if (lib != nullptr) {
        // §REVIEW-1213 U046#2：每條 return 都放掉這次 dlopen 的參照（以前每開一次對話框就多一份、不會還）
        struct LibCloser {
            void* h;
            ~LibCloser() { dlclose(h); }
        } libCloser {lib};
        using VkInstance = struct VkInstance_T*;
        using VkPhysicalDevice = struct VkPhysicalDevice_T*;
        enum VkResult { VK_SUCCESS = 0 };
        enum VkStructureType {
            VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
            VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1
        };
        struct VkApplicationInfo {
            int sType;
            const void* pNext;
            const char* pApplicationName;
            uint32_t applicationVersion;
            const char* pEngineName;
            uint32_t engineVersion;
            uint32_t apiVersion;
        };
        struct VkInstanceCreateInfo {
            int sType;
            const void* pNext;
            uint32_t flags;
            const VkApplicationInfo* pApplicationInfo;
            uint32_t enabledLayerCount;
            const char* const* ppEnabledLayerNames;
            uint32_t enabledExtensionCount;
            const char* const* ppEnabledExtensionNames;
        };
        // §REVIEW-1203：真正的 VkPhysicalDeviceLimits 含 VkDeviceSize，要 8-byte 對齊；少了 alignas 時整個
        // struct 只有 816 bytes，driver 寫滿 824 bytes 會寫出堆疊變數的範圍。下面的 static_assert 鎖住官方版面。
        struct alignas(8) VkPhysicalDeviceLimits { uint8_t pad[504]; };
        struct VkPhysicalDeviceSparseProperties { uint32_t pad[5]; };
        struct VkPhysicalDeviceProperties {
            uint32_t apiVersion;
            uint32_t driverVersion;
            uint32_t vendorID;
            uint32_t deviceID;
            uint32_t deviceType;
            char deviceName[256];
            uint8_t pipelineCacheUUID[16];
            VkPhysicalDeviceLimits limits;
            VkPhysicalDeviceSparseProperties sparseProperties;
        };
        // 64-bit（x64／aarch64）的官方版面；32-bit 的官方 limits 比較小，這個自訂 struct 只會更大、不會寫出界。
        static_assert(offsetof(VkPhysicalDeviceProperties, deviceName) == 20, "VkPhysicalDeviceProperties layout");
        static_assert(sizeof(void*) != 8 || offsetof(VkPhysicalDeviceProperties, limits) == 296, "VkPhysicalDeviceProperties layout");
        static_assert(sizeof(void*) != 8 || sizeof(VkPhysicalDeviceProperties) == 824, "VkPhysicalDeviceProperties layout");
        using PFN_vkGetInstanceProcAddr = void* (*)(VkInstance, const char*);
        using PFN_vkCreateInstance = int (*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
        using PFN_vkDestroyInstance = void (*)(VkInstance, const void*);
        using PFN_vkEnumeratePhysicalDevices = int (*)(VkInstance, uint32_t*, VkPhysicalDevice*);
        using PFN_vkGetPhysicalDeviceProperties = void (*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);

        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        if (gipa != nullptr) {
            auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
            if (createInst != nullptr) {
                VkApplicationInfo ai {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "VipleStream", 1, "VipleStream", 1, (1u << 22)};
                VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai, 0, nullptr, 0, nullptr};
                VkInstance inst = nullptr;
                if (createInst(&ici, nullptr, &inst) == VK_SUCCESS && inst != nullptr) {
                    auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
                    auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
                    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
                    QString gpuName;
                    if (enumDevs != nullptr && getProps != nullptr) {
                        uint32_t count = 0;
                        if (enumDevs(inst, &count, nullptr) == VK_SUCCESS && count > 0) {
                            std::vector<VkPhysicalDevice> pds(count);
                            if (enumDevs(inst, &count, pds.data()) >= 0 && count > 0) {
                                for (uint32_t i = 0; i < count; ++i) {
                                    VkPhysicalDeviceProperties props {};
                                    getProps(pds[i], &props);
                                    // 略過純 CPU (deviceType == 4) 若有硬體 GPU
                                    const QString candidate = printableAscii(QString::fromUtf8(props.deviceName), 80);
                                    if (!candidate.isEmpty() && (gpuName.isEmpty() || props.deviceType != 4)) {
                                        gpuName = candidate;
                                        if (props.deviceType == 2 || props.deviceType == 1) {
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (destroyInst != nullptr) {
                        destroyInst(inst, nullptr);
                    }
                    if (!gpuName.isEmpty()) {
                        return gpuName;
                    }
                }
            }
        }
    }
#if !defined(Q_OS_ANDROID)
    return sysfsGpuString();
#else
    return QStringLiteral("unknown");
#endif
#else
    return QStringLiteral("unknown");
#endif
}

QString codecName(StreamingPreferences::VideoCodecConfig cfg)
{
    switch (cfg) {
    case StreamingPreferences::VCC_AUTO: return QStringLiteral("Auto");
    case StreamingPreferences::VCC_FORCE_H264: return QStringLiteral("H.264");
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED: return QStringLiteral("HEVC");
    case StreamingPreferences::VCC_FORCE_AV1: return QStringLiteral("AV1");
    case StreamingPreferences::VCC_FORCE_PYROWAVE: return QStringLiteral("PyroWave");
    }
    return QStringLiteral("Auto");
}

QString frucSummary(const StreamingPreferences* prefs)
{
    if (!prefs->enableFrameInterpolation) {
        return QStringLiteral("Off");
    }
    if (prefs->rendererSelection == StreamingPreferences::RS_VULKAN) {
        return QStringLiteral("On (Vulkan)");
    }
    switch (prefs->frucBackend) {
    case StreamingPreferences::FB_GENERIC: return QStringLiteral("On (Generic)");
    case StreamingPreferences::FB_NVIDIA_OF: return QStringLiteral("On (NVOF)");
    case StreamingPreferences::FB_NCNN: return QStringLiteral("On (NCNN)");
    case StreamingPreferences::FB_SERVER_ASSIST: return QStringLiteral("On (Server-Assist)");
    case StreamingPreferences::FB_SERVER_ASSIST_LL: return QStringLiteral("On (Server-Assist-LL)");
    }
    return QStringLiteral("On");
}

QString languageSummary(const StreamingPreferences* prefs)
{
    const QString sys = QLocale::system().name();
    switch (prefs->language) {
    case StreamingPreferences::LANG_AUTO: return QStringLiteral("auto (%1)").arg(sys);
    case StreamingPreferences::LANG_EN: return QStringLiteral("en");
    case StreamingPreferences::LANG_FR: return QStringLiteral("fr");
    case StreamingPreferences::LANG_ZH_CN: return QStringLiteral("zh_CN");
    case StreamingPreferences::LANG_DE: return QStringLiteral("de");
    case StreamingPreferences::LANG_NB_NO: return QStringLiteral("nb_NO");
    case StreamingPreferences::LANG_RU: return QStringLiteral("ru");
    case StreamingPreferences::LANG_ES: return QStringLiteral("es");
    case StreamingPreferences::LANG_JA: return QStringLiteral("ja");
    case StreamingPreferences::LANG_VI: return QStringLiteral("vi");
    case StreamingPreferences::LANG_TH: return QStringLiteral("th");
    case StreamingPreferences::LANG_KO: return QStringLiteral("ko");
    case StreamingPreferences::LANG_HU: return QStringLiteral("hu");
    case StreamingPreferences::LANG_NL: return QStringLiteral("nl");
    case StreamingPreferences::LANG_SV: return QStringLiteral("sv");
    case StreamingPreferences::LANG_TR: return QStringLiteral("tr");
    case StreamingPreferences::LANG_UK: return QStringLiteral("uk");
    case StreamingPreferences::LANG_ZH_TW: return QStringLiteral("zh_TW");
    case StreamingPreferences::LANG_PT: return QStringLiteral("pt");
    case StreamingPreferences::LANG_PT_BR: return QStringLiteral("pt_BR");
    case StreamingPreferences::LANG_EL: return QStringLiteral("el");
    case StreamingPreferences::LANG_IT: return QStringLiteral("it");
    case StreamingPreferences::LANG_HI: return QStringLiteral("hi");
    case StreamingPreferences::LANG_PL: return QStringLiteral("pl");
    case StreamingPreferences::LANG_CS: return QStringLiteral("cs");
    case StreamingPreferences::LANG_HE: return QStringLiteral("he");
    case StreamingPreferences::LANG_CKB: return QStringLiteral("ckb");
    case StreamingPreferences::LANG_LT: return QStringLiteral("lt");
    case StreamingPreferences::LANG_ET: return QStringLiteral("et");
    case StreamingPreferences::LANG_BG: return QStringLiteral("bg");
    case StreamingPreferences::LANG_EO: return QStringLiteral("eo");
    case StreamingPreferences::LANG_TA: return QStringLiteral("ta");
    }
    return sys;
}

QString clipUtf16Safe(const QString& value, int maxChars)
{
    if (value.size() <= maxChars) {
        return value;
    }
    int end = qMax(0, maxChars);
    if (end > 0 && value.at(end - 1).isHighSurrogate()) {
        --end;
    }
    return value.left(end);
}

// §VIPLE-REPORT-ABUSE：改用 GitHub Issue Form 預填（template + 各欄位 id），
// 讓 repo 端能關掉空白 issue，並要求重現步驟與隱私確認；欄位 id 必須與
// .github/ISSUE_TEMPLATE/bug_report.yml 一致。
const char kIssueTemplate[] = "bug_report.yml";
const char kIssueLabels[] = "bug,from-app";

QString buildIssueFormUrl(const QString& title, const QVariantMap& fields)
{
    QUrl url(QString::fromLatin1(kIssueBaseUrl));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("template"), QString::fromLatin1(kIssueTemplate));
    query.addQueryItem(QStringLiteral("labels"), QString::fromLatin1(kIssueLabels));
    if (!title.isEmpty()) {
        query.addQueryItem(QStringLiteral("title"), title);
    }
    static const char* const kFieldOrder[] = {
        "platform", "versions", "environment", "logdrop_code", "description", "steps"
    };
    for (const char* key : kFieldOrder) {
        const QString value = fields.value(QString::fromLatin1(key)).toString();
        if (!value.isEmpty()) {
            query.addQueryItem(QString::fromLatin1(key), value);
        }
    }
    url.setQuery(query);
    return QString::fromUtf8(url.toEncoded(QUrl::FullyEncoded));
}

} // namespace

ProblemReporter::ProblemReporter(QObject* parent)
    : QObject(parent)
{
}

void ProblemReporter::resetDiagnosticsCache()
{
    m_HaveSecrets = false;
    m_HaveSystemInfo = false;
    m_CachedSecrets.clear();
    m_CachedOs.clear();
    m_CachedGpu.clear();
}

const QStringList& ProblemReporter::cachedSecrets() const
{
    if (!m_HaveSecrets) {
        m_CachedSecrets = collectKnownSecrets();
        m_HaveSecrets = true;
    }
    return m_CachedSecrets;
}

const QString& ProblemReporter::cachedOsString() const
{
    if (!m_HaveSystemInfo) {
        m_CachedOs = detectOsString();
        m_CachedGpu = detectGpuString();
        m_HaveSystemInfo = true;
    }
    return m_CachedOs;
}

const QString& ProblemReporter::cachedGpuString() const
{
    cachedOsString();
    return m_CachedGpu;
}

QString ProblemReporter::sanitizeForIssue(const QString& text, const QStringList& extraSecrets)
{
    QString s = LogRedactor::redact(text, extraSecrets);

    // 額外移除含帳號路徑、UUID、配對與序號等可能誤貼入描述的欄位
    static const QRegularExpression kWinUserPath(
        QStringLiteral("[A-Za-z]:\\\\Users\\\\[^\\\\\\s]+(?:\\\\[^\\s]*)?"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kUnixHomePath(
        QStringLiteral("(?:^|\\s)(?:/home/|/Users/)[^/\\s]+(?:/[^\\s]*)?"));
    static const QRegularExpression kUuid(
        QStringLiteral("\\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\b"));
    static const QRegularExpression kPinToken(
        QStringLiteral("\\b(?:uniqueid|cert|steam_?id|serial)\\s*[:=]\\s*\\S+"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kGithubToken(
        QStringLiteral("\\b(?:ghp|gho|ghu|ghs|ghr|github_pat)_[A-Za-z0-9_]{10,}\\b"));

    s.replace(kWinUserPath, QStringLiteral("<path>"));
    s.replace(kUnixHomePath, QStringLiteral(" <path>"));
    s.replace(kUuid, QStringLiteral("<uuid>"));
    s.replace(kPinToken, QStringLiteral("<redacted>"));
    s.replace(kGithubToken, QStringLiteral("<token>"));
    return s;
}

QString ProblemReporter::encodeGithubIssueUrl(const QString& title, const QVariantMap& fields, int maxUrlLength)
{
    QString t = title.trimmed();
    QVariantMap f = fields;
    QString encoded = buildIssueFormUrl(t, f);
    if (encoded.size() <= maxUrlLength) {
        return encoded;
    }

    // 先縮短 title（上限 80 字），再依「描述 → 環境摘要 → 步驟」順序二分裁切，
    // 絕不在 UTF-16 surrogates 或 %XX 中間切斷。
    if (t.size() > 80) {
        t = clipUtf16Safe(t, 77) + QStringLiteral("...");
        encoded = buildIssueFormUrl(t, f);
        if (encoded.size() <= maxUrlLength) {
            return encoded;
        }
    }

    const QString suffix = QStringLiteral("\n...(truncated)");
    auto fitField = [&](const char* key) {
        const QString original = f.value(QString::fromLatin1(key)).toString();
        if (original.isEmpty()) {
            return;
        }
        int lo = 0;
        int hi = original.size();
        QVariantMap best;
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            QVariantMap candidate = f;
            if (mid == 0) {
                candidate.remove(QString::fromLatin1(key));
            }
            else {
                candidate.insert(QString::fromLatin1(key), clipUtf16Safe(original, mid) + suffix);
            }
            if (buildIssueFormUrl(t, candidate).size() <= maxUrlLength) {
                best = candidate;
                lo = mid + 1;
            }
            else {
                hi = mid - 1;
            }
        }
        if (!best.isEmpty()) {
            f = best;
        }
        else {
            f.remove(QString::fromLatin1(key));
        }
    };

    fitField("description");
    encoded = buildIssueFormUrl(t, f);
    if (encoded.size() <= maxUrlLength) {
        return encoded;
    }
    fitField("environment");
    encoded = buildIssueFormUrl(t, f);
    if (encoded.size() <= maxUrlLength) {
        return encoded;
    }
    f.remove(QStringLiteral("steps"));
    encoded = buildIssueFormUrl(t, f);
    if (encoded.size() <= maxUrlLength) {
        return encoded;
    }
    f.remove(QStringLiteral("environment"));
    encoded = buildIssueFormUrl(t, f);
    if (encoded.size() <= maxUrlLength) {
        return encoded;
    }
    // §REVIEW-1203：剩下的是平台、版本、LogDrop 代碼這些短欄位；中文標題每字 percent-encode 成 9 字元，
    // 先二分截短標題（必要時整個拿掉），不要直接退回連平台與代碼都沒有的空白表單。
    {
        const QString original = t;
        auto clipTitle = [&original](int n) -> QString {
            if (n <= 0) {
                return QString();
            }
            if (n >= original.size()) {
                return original;
            }
            QString clipped = clipUtf16Safe(original, n);
            clipped += QStringLiteral("...");
            return clipped;
        };
        int lo = 0;
        int hi = original.size();
        int bestLen = -1;
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            if (buildIssueFormUrl(clipTitle(mid), f).size() <= maxUrlLength) {
                bestLen = mid;
                lo = mid + 1;
            }
            else {
                hi = mid - 1;
            }
        }
        if (bestLen >= 0) {
            return buildIssueFormUrl(clipTitle(bestLen), f);
        }
    }
    return buildIssueFormUrl(QString(), QVariantMap {});
}

QVariantMap ProblemReporter::checkRateLimit(const QString& kind, bool consume)
{
    const bool upload = kind == QLatin1String("upload");
    QSettings settings;
    settings.beginGroup(QStringLiteral("reportThrottle"));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 last = settings.value(upload ? QStringLiteral("lastUpload") : QStringLiteral("lastOpen"), 0).toLongLong();
    const qint64 cooldownMs = (upload ? kUploadCooldownSeconds : kOpenCooldownSeconds) * 1000LL;
    const QString day = QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd"));
    const int dayCount = settings.value(QStringLiteral("day")).toString() == day
            ? settings.value(QStringLiteral("dayCount")).toInt()
            : 0;

    bool allowed = true;
    QString reason;
    qint64 retrySeconds = 0;
    if (last > 0 && now - last < cooldownMs) {
        allowed = false;
        reason = QStringLiteral("cooldown");
        retrySeconds = (cooldownMs - (now - last) + 999) / 1000;
    }
    if (upload && allowed && dayCount >= kUploadDailyLimit) {
        allowed = false;
        reason = QStringLiteral("daily");
        const QDateTime nextMidnight(QDate::currentDate().addDays(1), QTime(0, 0));
        retrySeconds = qMax<qint64>(1, (QDateTime::currentDateTime().msecsTo(nextMidnight) + 999) / 1000);
    }

    int effectiveDayCount = dayCount;
    if (allowed && consume) {
        if (upload) {
            settings.setValue(QStringLiteral("lastUpload"), now);
            settings.setValue(QStringLiteral("day"), day);
            settings.setValue(QStringLiteral("dayCount"), dayCount + 1);
            effectiveDayCount = dayCount + 1;
        }
        else {
            settings.setValue(QStringLiteral("lastOpen"), now);
        }
        settings.sync();
    }
    settings.endGroup();

    QVariantMap out;
    out.insert(QStringLiteral("allowed"), allowed);
    out.insert(QStringLiteral("reason"), reason);
    out.insert(QStringLiteral("retryAfterSeconds"), retrySeconds);
    // §REVIEW-1215 R047：consume 這次已把 dayCount 加 1，剩餘次數要用更新後的值算，原本用舊值會多報 1 次
    out.insert(QStringLiteral("dailyRemaining"), qMax(0, kUploadDailyLimit - effectiveDayCount));
    qInfo().nospace() << "[VIPLE-REPORT] rate kind=" << (upload ? "upload" : "open")
                      << " allowed=" << (allowed ? 1 : 0) << " reason=" << reason
                      << " retry=" << retrySeconds << " dayCount=" << dayCount;
    return out;
}

QVariantMap ProblemReporter::collectDiagnostics(bool vrActive, const QString& serverVersion) const
{
    const StreamingPreferences* prefs = StreamingPreferences::get();
    const QStringList& secrets = cachedSecrets();

    QString platform;
#if defined(Q_OS_WIN32)
    platform = vrActive ? QStringLiteral("Windows (VR)") : QStringLiteral("Windows Desktop");
#elif defined(Q_OS_ANDROID)
    platform = QStringLiteral("Quest (Android)");
#elif defined(Q_OS_LINUX)
    if (SfEnv::isSteamFrame() || vrActive) {
        platform = QStringLiteral("Steam Frame (VR)");
    }
    else {
        platform = QStringLiteral("Linux Desktop");
    }
#elif defined(Q_OS_DARWIN)
    platform = QStringLiteral("macOS Desktop");
#else
    platform = QStringLiteral("Desktop");
#endif

    const QString clientVer = QString::fromLatin1(VERSION_STR);
    const QString srvVer = serverVersion.trimmed().isEmpty() ? QStringLiteral("unknown") : serverVersion.trimmed();
    const QString osStr = sanitizeForIssue(cachedOsString(), secrets);
    const QString gpuStr = sanitizeForIssue(cachedGpuString(), secrets);

    const QString resStr = prefs->autoResolution
            ? QStringLiteral("auto")
            : QStringLiteral("%1x%2").arg(prefs->width).arg(prefs->height);
    const QString fpsStr = prefs->autoFps
            ? QStringLiteral("auto")
            : QStringLiteral("%1fps").arg(prefs->fps);
    QString codecStr = codecName(prefs->videoCodecConfig);
    if (prefs->enableHdr) {
        codecStr += QStringLiteral(" HDR");
    }
    if (prefs->enableYUV444) {
        codecStr += QStringLiteral(" YUV444");
    }
    const QString bitrateStr = (prefs->bitrateKbps % 1000 == 0)
            ? QStringLiteral("%1 Mbps").arg(prefs->bitrateKbps / 1000)
            : QStringLiteral("%1 Mbps").arg(prefs->bitrateKbps / 1000.0, 0, 'f', 1);
    const QString frucStr = frucSummary(prefs);
    const QString vrStr = vrActive ? QStringLiteral("Yes") : QStringLiteral("No");
    const QString streamSummary = QStringLiteral("%1 @ %2, %3, %4, FRUC: %5, VR: %6")
            .arg(resStr, fpsStr, codecStr, bitrateStr, frucStr, vrStr);
    const QString localeStr = languageSummary(prefs);

    QVariantMap m;
    m.insert(QStringLiteral("platform"), sanitizeForIssue(platform, secrets));
    m.insert(QStringLiteral("clientVersion"), sanitizeForIssue(clientVer, secrets));
    m.insert(QStringLiteral("serverVersion"), sanitizeForIssue(srvVer, secrets));
    m.insert(QStringLiteral("os"), osStr);
    m.insert(QStringLiteral("gpu"), gpuStr);
    m.insert(QStringLiteral("streamSummary"), sanitizeForIssue(streamSummary, secrets));
    m.insert(QStringLiteral("locale"), sanitizeForIssue(localeStr, secrets));
    return m;
}

QVariantMap ProblemReporter::prepareIssueUrls(const QString& userTitle,
                                              const QString& userDescription,
                                              bool vrActive,
                                              const QString& serverVersion,
                                              const QString& logCode,
                                              bool logUploadAttempted,
                                              const QString& logError) const
{
    const QStringList& secrets = cachedSecrets();
    const QVariantMap diag = collectDiagnostics(vrActive, serverVersion);

    const QString platform = diag.value(QStringLiteral("platform")).toString();
    const QString clientVer = diag.value(QStringLiteral("clientVersion")).toString();
    const QString serverVer = diag.value(QStringLiteral("serverVersion")).toString();
    const QString osStr = diag.value(QStringLiteral("os")).toString();
    const QString gpuStr = diag.value(QStringLiteral("gpu")).toString();
    const QString streamStr = diag.value(QStringLiteral("streamSummary")).toString();
    const QString localeStr = diag.value(QStringLiteral("locale")).toString();

    QString cleanTitle = sanitizeForIssue(userTitle.trimmed(), secrets);
    if (cleanTitle.isEmpty()) {
        cleanTitle = QStringLiteral("[Bug]: ");
    }
    else if (!cleanTitle.startsWith(QLatin1Char('['))) {
        cleanTitle = QStringLiteral("[Bug]: ") + cleanTitle;
    }

    QString logLine;
    if (!logCode.trimmed().isEmpty()) {
        logLine = QStringLiteral("LogDrop code: ") + sanitizeForIssue(logCode.trimmed(), secrets);
    }
    else if (logUploadAttempted) {
        const QString cleanErr = sanitizeForIssue(logError.trimmed(), secrets);
        logLine = QStringLiteral("LogDrop upload failed (%1)").arg(cleanErr.isEmpty() ? QStringLiteral("error") : cleanErr);
    }
    else {
        logLine = QStringLiteral("LogDrop: not attached");
    }

    const QString cleanDesc = sanitizeForIssue(userDescription.trimmed(), secrets);

    QStringList bodyLines;
    bodyLines << QStringLiteral("### Environment")
              << QStringLiteral("- Platform: %1").arg(platform)
              << QStringLiteral("- Client / Server: %1 / %2").arg(clientVer, serverVer)
              << QStringLiteral("- OS: %1").arg(osStr)
              << QStringLiteral("- GPU: %1").arg(gpuStr)
              << QStringLiteral("- Stream: %1").arg(streamStr)
              << QStringLiteral("- Locale: %1").arg(localeStr)
              << QStringLiteral("- %1").arg(logLine)
              << QString()
              << QStringLiteral("### Description")
              << (cleanDesc.isEmpty() ? QStringLiteral("_Please describe what happened and steps to reproduce._") : cleanDesc);

    const QString fullBody = bodyLines.join(QLatin1Char('\n'));
    const QString environmentText = QStringLiteral("OS: %1\nGPU: %2\nStream: %3\nLocale: %4")
            .arg(osStr, gpuStr, streamStr, localeStr);

    QVariantMap fields;
    fields.insert(QStringLiteral("platform"), platform);
    fields.insert(QStringLiteral("versions"), QStringLiteral("client %1 / server %2").arg(clientVer, serverVer));
    fields.insert(QStringLiteral("environment"), environmentText);
    fields.insert(QStringLiteral("logdrop_code"), logCode.trimmed().isEmpty() ? QString() : sanitizeForIssue(logCode.trimmed(), secrets));
    fields.insert(QStringLiteral("description"), cleanDesc);
    const QString browserUrl = encodeGithubIssueUrl(cleanTitle, fields, kBrowserMaxUrlLength);

    // QR code 限制更嚴格：超過 kQrMaxUrlLength 時自動精簡為僅帶平台、版本與 log 代碼。
    QString qrUrl = buildIssueFormUrl(cleanTitle, fields);
    bool qrCompact = false;
    if (qrUrl.size() > kQrMaxUrlLength) {
        qrCompact = true;
        QVariantMap compactFields;
        compactFields.insert(QStringLiteral("platform"), platform);
        compactFields.insert(QStringLiteral("versions"), QStringLiteral("client %1 / server %2").arg(clientVer, serverVer));
        if (!logCode.trimmed().isEmpty()) {
            compactFields.insert(QStringLiteral("logdrop_code"), sanitizeForIssue(logCode.trimmed(), secrets));
        }
        const QString shortTitle = cleanTitle == QStringLiteral("[Bug]: ")
                ? QStringLiteral("[Bug]")
                : clipUtf16Safe(cleanTitle, 60);
        qrUrl = encodeGithubIssueUrl(shortTitle, compactFields, kQrMaxUrlLength);
    }

    QVariantMap out;
    out.insert(QStringLiteral("browserUrl"), browserUrl);
    out.insert(QStringLiteral("qrUrl"), qrUrl);
    out.insert(QStringLiteral("qrCompact"), qrCompact);
    out.insert(QStringLiteral("previewText"), fullBody);
    out.insert(QStringLiteral("diagnostics"), diag);
    return out;
}

QString ProblemReporter::qrImageSource(const QString& url) const
{
    if (url.isEmpty()) {
        return QString();
    }
    return QStringLiteral("image://qrcode/") + QString::fromUtf8(QUrl::toPercentEncoding(url));
}

bool ProblemReporter::openIssueUrl(const QString& url)
{
    // §REVIEW-1215 R047：目前唯一呼叫端 ReportProblemDialog.qml 只傳 prepareIssueUrls() 產生的 GitHub https 網址，
    // 不接受外部或使用者可控字串；未來若要開放外部網址需重新限制 scheme
    if (url.isEmpty()) {
        return false;
    }
    m_LastOpenedUrl = url;
    emit lastOpenedUrlChanged();

    const QString dumpPath = GlobalCommandLineParser::devReportDumpPath();
    if (!dumpPath.isEmpty()) {
        QSaveFile f(dumpPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(url.toUtf8());
            f.commit();
        }
        qInfo().nospace() << "[VIPLE-REPORT] intercepted urlLen=" << url.size();
        return true;
    }

    const bool ok = QDesktopServices::openUrl(QUrl::fromEncoded(url.toUtf8()));
    qInfo().nospace() << "[VIPLE-REPORT] open browser ok=" << (ok ? 1 : 0) << " urlLen=" << url.size();
    return ok;
}

void ProblemReporter::copyToClipboard(const QString& text) const
{
    if (QClipboard* cb = QGuiApplication::clipboard()) {
        cb->setText(text);
        qInfo().nospace() << "[VIPLE-REPORT] copied url len=" << text.size();
    }
}

void ProblemReporter::logAction(const QString& action) const
{
    qInfo().nospace() << "[VIPLE-REPORT] " << printableAscii(action, 96);
}
