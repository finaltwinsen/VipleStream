#include "commandlineparser.h"
#include "backend/xrshell.h"                // §VR-SHELL：--vr-shell 的格式檢查
#include "backend/vrpreflight.h"            // §VR-PREFLIGHT：--vr-test-preflight 的格式檢查（header-only，不依賴 Qt）
#include "streaming/video/bitstreamdump.h"  // §SF-PROBE：stream --dump-bitstream
#include "streaming/vr/vrnetbench.h"        // §VR-NETBENCH：--vr-netbench
#include "streaming/vr/vrtracking.h"        // dev：--vr-synthetic-uplink-gap
#include "streaming/vr/vruplinkreplay.h"    // dev：--vr-synthetic-uplink-replay 的格式
#include "streaming/vr/vrlaunchparams.h"   // §VR-EMU-FOV：--vr-fov
#include "streaming/xr/xrdevknobs.h"        // §VR-FOVEA-REPROJ：--vr-fovea-layers、--vr-test-pose-offset（header-only，不依賴 OpenXR）
#include "streaming/xr/xrtimeline.h"        // §VR-SYNTH-TIMELINE：--vr-test-max-step
#include "streaming/vr/vrgamemv.h"
#include "streaming/xr/xrlatchstats.h"      // §VR-LDIAG：--vr-test-jitter 的格式檢查（header-only，不依賴 OpenXR）

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QFileInfo>
#include <QRegularExpression>
#include <QUrl>

#include <Limelight.h>  // §VR：VIPLE_VR_* 範圍常數
#include <VrRepairRtt.h>  // §VR-REPAIR-RTT：--vr-repair-idle 的 VRRR_IDLE_*（header-only）

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(Q_OS_WIN)
#include <qt_windows.h>
// Windows uses leading-underscore _exit; POSIX has unprefixed _exit in <unistd.h>.
#  include <process.h>
#  define VS_FAST_EXIT(code) ::_exit(code)
#else
#  include <unistd.h>
#  define VS_FAST_EXIT(code) ::_exit(code)
#endif

static bool inRange(int value, int min, int max)
{
    return value >= min && value <= max;
}

// This method returns key's value from QMap where the key is a QString.
// Key matching is case insensitive.
template <typename T>
static T mapValue(QMap<QString, T> map, QString key)
{
    for(auto& item : map.toStdMap()) {
        if (QString::compare(item.first, key, Qt::CaseInsensitive) == 0) {
            return item.second;
        }
    }
    return T();
}

class CommandLineParser : public QCommandLineParser
{
public:
    enum MessageType {
        Info,
        Error
    };

    void setupCommonOptions()
    {
        setSingleDashWordOptionMode(QCommandLineParser::ParseAsLongOptions);
        addHelpOption();
        addVersionOption();
    }

    void handleHelpAndVersionOptions()
    {
        if (isSet("help")) {
            showInfo(helpText());
        }
        if (isSet("version")) {
            showVersion();
        }
    }

    void handleUnknownOptions()
    {
        if (!unknownOptionNames().isEmpty()) {
            showError(QString("Unknown options: %1").arg(unknownOptionNames().join(", ")));
        }
    }

    void showMessage(QString message, MessageType type) const
    {
        message = message.endsWith('\n') ? message : message + '\n';
        fputs(qPrintable(message), type == Info ? stdout : stderr);
    }

    // VipleStream: --help / --version / parse-error paths bail out from
    // deep inside main() *after* QGuiApplication, SDL_InitSubSystem(VIDEO),
    // atexit(SDL_Quit), and file-scope static QRegularExpressions have all
    // been set up.  Plain exit() runs atexit handlers + static destructors,
    // and on Windows that hits an ordering trap: Qt's static cleanup logs
    // a few messages on the way out, those go through main.cpp's
    // logToLoggerStream() which calls QString::replace(k_RikeyRegex, ...),
    // but k_RikeyRegex's destructor has already fired -> "called on an
    // invalid QRegularExpression object" warning + a 0xC0000409 fail-fast
    // ~10% of the time.  Running back-to-back also occasionally leaves a
    // zombie process stuck inside SDL_Quit (see scripts/build_moonlight_
    // package.cmd line 28's "zombie VipleStream.exe" warning).
    //
    // _exit() skips atexit + static destructors entirely, which is exactly
    // what we want for these short fast-paths -- there's no per-process
    // state worth flushing, and the help/error text was already written
    // via fputs above so we just flush stdio buffers and bail.
    [[ noreturn ]] void fastExit(int code) const
    {
        std::fflush(stdout);
        std::fflush(stderr);
        VS_FAST_EXIT(code);
    }

    [[ noreturn ]] void showInfo(QString message) const
    {
        showMessage(message, Info);
        fastExit(0);
    }

    // VipleStream：QCommandLineParser::showVersion() 不是 virtual，且走一般的 ::exit()——
    // 正是上面那段註解描述的 static destructor / SDL_Quit 競態路徑。1.5.271 實測 `--version`
    // 三次裡兩次卡在 SDL_Quit 不結束、一次 0xC0000409。這裡用同名成員遮蔽它，讓 --version
    // 與 --help 走同一條 fastExit（輸出格式與 Qt 相同：「<name> <version>」）。
    [[ noreturn ]] void showVersion() const
    {
        showInfo(QCoreApplication::applicationName() + " " + QCoreApplication::applicationVersion());
    }

    [[ noreturn ]] void showError(QString message) const
    {
        showMessage(message + "\n\n" + helpText(), Error);
        fastExit(1);
    }

    int getIntOption(QString name) const
    {
        bool ok;
        int intValue = value(name).toInt(&ok);
        if (!ok) {
            showError(QString("Invalid %1 value: %2").arg(name, value(name)));
        }
        return intValue;
    }

    bool getToggleOptionValue(QString name, bool defaultValue) const
    {
        QRegularExpression re(QString("^(%1|no-%1)$").arg(name));
        QStringList options = optionNames().filter(re);
        if (options.isEmpty()) {
            return defaultValue;
        } else {
            return options.last() == name;
        }
    }

    QString getChoiceOptionValue(QString name) const
    {
        if (!m_Choices[name].contains(value(name), Qt::CaseInsensitive)) {
            showError(QString("Invalid %1 choice: %2").arg(name, value(name)));
        }
        return value(name);
    }

    QPair<int,int> getResolutionOptionValue(QString name) const
    {
        static QRegularExpression re("^(\\d+)x(\\d+)$", QRegularExpression::CaseInsensitiveOption);
        auto match = re.match(value(name));
        if (!match.hasMatch()) {
            showError(QString("Invalid %1 format: %2").arg(name, value(name)));
        }
        bool okW = false;
        bool okH = false;
        const int w = match.captured(1).toInt(&okW);
        const int h = match.captured(2).toInt(&okH);
        // §REVIEW-1119：超過 int 範圍時 toInt 不帶 ok 會靜默回 0，呼叫端會把它當成合法寬高。
        if (!okW || !okH) {
            showError(QString("Invalid %1 format: %2").arg(name, value(name)));
        }
        return qMakePair(w, h);
    }

    void addFlagOption(QString name, QString descriptiveName)
    {
        addOption(QCommandLineOption(name, QString("Use %1.").arg(descriptiveName)));
    }

    void addToggleOption(QString name, QString descriptiveName)
    {
        addOption(QCommandLineOption(name, QString("Use %1.").arg(descriptiveName)));
        addOption(QCommandLineOption("no-" + name, QString("Do not use %1.").arg(descriptiveName)));
    }

    void addValueOption(QString name, QString descriptiveName)
    {
        addOption(QCommandLineOption(name, QString("Specify %1 to use.").arg(descriptiveName), name));
    }

    void addChoiceOption(QString name, QString descriptiveName, QStringList choices)
    {
        addOption(QCommandLineOption(name, QString("Select %1: %2.").arg(descriptiveName, choices.join('/')), name));
        m_Choices[name] = choices;
    }

    // 已經拿掉的參數：收下（舊捷徑要照常開串流）、不列在說明裡，有帶就由 warnIfObsolete 印一行警告
    void addObsoleteOption(QString name, bool takesValue)
    {
        QCommandLineOption option(name, QString(), takesValue ? name : QString());
        option.setFlags(QCommandLineOption::HiddenFromHelp);
        addOption(option);
    }

    void warnIfObsolete(QString name) const
    {
        if (isSet(name)) {
            showMessage(QString("Warning: --%1 no longer has any effect").arg(name), Error);
        }
    }

private:
    QMap<QString, QStringList> m_Choices;
};

// §SF-PROBE（M2a）：整數選項＋範圍檢查（超出範圍走 showError，結束碼 1）。
static int getBoundedIntOption(const CommandLineParser& parser, const QString& name, int min, int max)
{
    const int value = parser.getIntOption(name);
    if (!inRange(value, min, max)) {
        parser.showError(QString("%1 must be within %2-%3").arg(name).arg(min).arg(max));
    }
    return value;
}

// §SF-PROBE（M2a）：decode-bench 的幀號清單。"3,10,20-24" → 3,10,20,21,22,23,24（排序、去重）。
// 只接受非負整數與 a-b（a<=b）區間；總數上限 100000，防止打錯字展開成巨大清單。
static bool parseFrameList(const QString& text, QList<int>& out)
{
    static const qint64 k_MaxEntries = 100000;
    const QStringList parts = text.split(',', Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return false;
    }
    for (const QString& rawPart : parts) {
        const QString part = rawPart.trimmed();
        const int dash = part.indexOf('-');
        bool ok1 = false;
        bool ok2 = false;
        if (dash > 0) {
            const int first = part.left(dash).toInt(&ok1);
            const int last = part.mid(dash + 1).toInt(&ok2);
            if (!ok1 || !ok2 || first < 0 || last < first ||
                    (qint64)last - first + 1 + out.size() > k_MaxEntries) {
                return false;
            }
            for (qint64 i = first; i <= last; i++) {
                out.append((int)i);
            }
        }
        else {
            const int value = part.toInt(&ok1);
            if (!ok1 || value < 0 || out.size() + 1 > k_MaxEntries) {
                return false;
            }
            out.append(value);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return true;
}

// §SF-PROBE（M2a）：探測動作只接受「動作名稱」這一個位置參數；多出來的多半是打錯
// （例如把 --device 的值直接寫在後面），直接報錯比默默忽略好。
static void rejectExtraPositionals(const CommandLineParser& parser, int expected)
{
    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.size() > expected) {
        parser.showError(QString("Unexpected argument(s): %1").arg(posArgs.mid(expected).join(' ')));
    }
}

// 已知動作表：parse() 與 earlyProbeAction() 共用，兩者對同一組 argv 一定得出同一個動作。
namespace {
struct ActionEntry {
    const char* name;
    GlobalCommandLineParser::ParseResult result;
    bool earlyProbe;    // §SF-PROBE：main.cpp 在 QGuiApplication 之前以 QCoreApplication 派發
};

const ActionEntry k_Actions[] = {
    {"quit",         GlobalCommandLineParser::QuitRequested,        false},
    {"stream",       GlobalCommandLineParser::StreamRequested,      false},
    {"pair",         GlobalCommandLineParser::PairRequested,        false},
    {"list",         GlobalCommandLineParser::ListRequested,        false},
    {"fruc-offline",     GlobalCommandLineParser::FrucOfflineRequested,    false},
    {"xr-toast-preview", GlobalCommandLineParser::XrToastPreviewRequested, false},
    {"xr-status-preview", GlobalCommandLineParser::XrStatusPreviewRequested, false},
    {"xr-probe",     GlobalCommandLineParser::XrProbeRequested,     true},
    {"v4l2-probe",   GlobalCommandLineParser::V4l2ProbeRequested,   true},
    {"decode-bench", GlobalCommandLineParser::DecodeBenchRequested, true},
    {"play",         GlobalCommandLineParser::PlayRequested,        false},
};
}

GlobalCommandLineParser::GlobalCommandLineParser()
{
}

GlobalCommandLineParser::~GlobalCommandLineParser()
{
}

namespace {
QString& devUpdateUrlStorage()
{
    static QString url;
    return url;
}
QString& devLogdropUrlStorage()
{
    static QString url;
    return url;
}
QString& devReportDumpPathStorage()
{
    static QString path;
    return path;
}
bool isLoopbackHttpUrl(const QString& url)
{
    if (url.isEmpty() || url.size() > 2048) {
        return false;
    }
    const QUrl u(url, QUrl::StrictMode);
    if (!u.isValid() || u.isRelative() || !u.userInfo().isEmpty()) {
        return false;
    }
    if (u.scheme().toLower() != QLatin1String("http")) {
        return false;
    }
    const QString host = u.host().toLower();
    return host == QLatin1String("127.0.0.1") || host == QLatin1String("localhost");
}
}

QString GlobalCommandLineParser::devUpdateUrl()
{
    return devUpdateUrlStorage();
}

QString GlobalCommandLineParser::devLogdropUrl()
{
    return devLogdropUrlStorage();
}

QString GlobalCommandLineParser::devReportDumpPath()
{
    return devReportDumpPathStorage();
}

bool GlobalCommandLineParser::isAllowedDevUpdateUrl(const QString& url)
{
    if (url.isEmpty() || url.size() > 2048) {
        return false;
    }
    if (url.contains(QLatin1Char('\\')) || url.contains(QLatin1Char('@'))
            || url.contains(QLatin1Char(' ')) || url.contains(QLatin1Char('\t'))
            || url.contains(QLatin1Char('\n')) || url.contains(QLatin1Char('\r'))) {
        return false;
    }
    // %2e%2e 解出來就是 ..。QUrl 不一定會先解路徑再讓我們看。
    if (url.toLower().contains(QLatin1String("%2e%2e"))) {
        return false;
    }
    const QUrl u(url, QUrl::StrictMode);
    if (!u.isValid() || u.isRelative() || !u.userInfo().isEmpty() || u.hasQuery() || u.hasFragment()) {
        return false;
    }
    if (u.host().isEmpty()) {
        return false;
    }
    for (const QString& segment : u.path().split(QLatin1Char('/'))) {
        if (segment == QLatin1String("..")) {
            return false;
        }
    }
    const QString scheme = u.scheme().toLower();
    const QString host = u.host().toLower();
    if (scheme == QLatin1String("https")) {
        return true;
    }
    if (scheme == QLatin1String("http")) {
        return host == QLatin1String("127.0.0.1") || host == QLatin1String("localhost");
    }
    return false;
}

GlobalCommandLineParser::ParseResult GlobalCommandLineParser::parse(const QStringList &args)
{
    // 每次解析都清掉，避免上一輪的測試網址留在這個行程裡。
    devUpdateUrlStorage().clear();
    devLogdropUrlStorage().clear();
    devReportDumpPathStorage().clear();
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Starts Moonlight normally if no arguments are given.\n"
        "\n"
        "Available actions:\n"
        "  list            List the available apps on a host\n"
        "  quit            Quit the currently running app\n"
        "  stream          Start streaming an app\n"
        "  pair            Pair a new host\n"
        "  fruc-offline    Offline FRUC quality measurement (dev-only)\n"
        "  xr-toast-preview  Render a headset toast image to PNG (dev-only)\n"
        "  xr-status-preview  Render the headset stream status panel in every language to PNG (dev-only)\n"
        "  xr-probe        Probe the OpenXR runtime (Steam Frame bring-up)\n"
        "  v4l2-probe      Probe V4L2 stateful video decoders (Steam Frame bring-up)\n"
        "  decode-bench    Benchmark a video decoder on a recorded bitstream (dev)\n"
        "  play            Play a video file or URL in the headset (Steam Frame)\n"
        "\n"
        "See 'moonlight <action> --help' for help of specific action."
    );
    parser.addPositionalArgument("action", "Action to execute", "<action>");
    // §VR-PREFLIGHT（dev）：其他 dev 旗標都掛在 stream 動作上，這一個要在一般啟動（GUI）用——往返時間檢查
    // 只在 GUI 的 VR 啟動器裡，stream 動作（子行程）沒有它
    parser.addValueOption("vr-test-preflight", "(dev) scripted round-trip samples for the check the GUI runs before it starts a VR stream, "
                          "instead of measuring (not saved; only without an action): comma-separated <ms>[*<count>] or "
                          "x[*<count>], x = no answer; the last item repeats, e.g. 150*8,30");
    parser.addValueOption("vr-shell", "(dev) headset VR interface: \"<xr|noxr|off>[,dump=<sec>:<png>][,test=<script>]\" (xr is the default on the Steam Frame; off = use the window)");
    parser.addValueOption("dev-video", "(dev) open the video mode page at start: \"<tab>[,url=<url>][,grab=<sec>:<png>][,play=<sec>][,host=<name>][,dir=<path>]\"");
    parser.addFlagOption("dev-netbench", "(dev) start the VR network test (Settings > Test network) as soon as a VR host is online");
    // §XR-APPKEY：main() 在 parser 之前就從 argv 讀這個旗標（backend/xrappkeyenv.h），這裡只登記，免得被當成未知選項
    parser.addFlagOption("no-xr-appkey", "(dev) Steam Frame: keep Steam's SteamAppId for OpenXR instead of switching to SteamVR's "
                                         "STEAMVR_APPKEY (slower VR start); also passed to VR streams started from here. Not saved");
    parser.addValueOption("dev-update-url", "(dev) this run only: check and download updates from <base>/releases/latest "
                          "(http://127.0.0.1, http://localhost, or https; not saved)");
    parser.addValueOption("dev-logdrop-url", "(dev) this run only: override LogDrop endpoint (http://127.0.0.1 or http://localhost only)");
    parser.addValueOption("dev-report-dump", "(dev) this run only: write intercepted problem-report URL to <path> instead of opening browser");
    const bool parsedOk = parser.parse(args);
    auto posArgs = parser.positionalArguments();

    if (posArgs.isEmpty()) {
        // §REVIEW-1215 R050：GUI 啟動路徑的解析失敗（例如值選項漏給值）不可以靜默吞掉照常開 GUI，
        // 直接報錯退出；只有帶子命令時才放行，讓各子命令 parser 重新解析自己的選項。
        if (!parsedOk) {
            parser.showError(parser.errorText());
        }
        // This method will not return and terminates the process if --version
        // or --help is specified
        parser.handleHelpAndVersionOptions();
        parser.handleUnknownOptions();
        if (parser.isSet("vr-test-preflight")) {
            // 格式在這裡就檢查（寫錯不可以默默變成照常量測）；實際使用在 VrPreflightCheck
            const QString spec = parser.value("vr-test-preflight");
            vrpreflight::TestScript script;
            std::string scriptErr;
            if (spec.isEmpty() || !script.configure(spec.toStdString(), &scriptErr)) {
                parser.showError(QString("vr-test-preflight: %1 (got '%2')")
                                     .arg(spec.isEmpty() ? QString("a spec is required") : QString::fromStdString(scriptErr), spec));
            }
            m_VrTestPreflight = spec;
        }
        m_DevVideo = parser.value("dev-video");
        m_DevNetBench = parser.isSet("dev-netbench");
        if (parser.isSet("dev-update-url")) {
            QString base = parser.value("dev-update-url").trimmed();
            while (base.endsWith(QLatin1Char('/'))) {
                base.chop(1);
            }
            if (!isAllowedDevUpdateUrl(base)) {
                parser.showError(QString("dev-update-url: only http://127.0.0.1, http://localhost, or https is allowed (got '%1')").arg(base));
            }
            devUpdateUrlStorage() = base;
        }
        if (parser.isSet("dev-logdrop-url")) {
            const QString url = parser.value("dev-logdrop-url").trimmed();
            if (!isLoopbackHttpUrl(url)) {
                parser.showError(QString("dev-logdrop-url: only http://127.0.0.1 or http://localhost is allowed (got '%1')").arg(url));
            }
            devLogdropUrlStorage() = url;
        }
        if (parser.isSet("dev-report-dump")) {
            devReportDumpPathStorage() = parser.value("dev-report-dump").trimmed();
        }
        if (parser.isSet("vr-shell")) {
            XrShell::Config shellConfig;
            QString shellErr;
            if (!XrShell::parseSpec(parser.value("vr-shell"), &shellConfig, &shellErr)) {
                parser.showError(QString("vr-shell: %1 (got '%2')").arg(shellErr, parser.value("vr-shell")));
            }
            m_VrShell = parser.value("vr-shell");
        }
        return NormalStartRequested;
    }
    else {
        // If users supply arguments that accept values prior to the "quit"
        // or "stream" positional arguments, we will not be able to correctly
        // parse the value out of the input because this QCommandLineParser
        // doesn't know about all of the options that "quit" and "stream"
        // commands can accept. To work around this issue, we just look
        // for "quit" or "stream" positional arguments anywhere.
        for (int i = 0; i < posArgs.size(); i++) {
            QString action = posArgs.at(i).toLower();
            for (const ActionEntry& entry : k_Actions) {
                if (action == QLatin1String(entry.name)) {
                    return entry.result;
                }
            }
        }

        parser.showError(QString("Invalid action"));
    }
}

// §REVIEW-1104：這三個選項會吃下一個參數。--opt=value 的值已在同一個參數裡，不能再跳下一個。
// 對齊 ParseAsLongOptions，-name 與 --name 都算。
static bool optionValueIsNextArg(const char* arg)
{
    static const char* k_Names[] = {
        "dev-video",
        "dev-update-url",
        "dev-logdrop-url",
        "dev-report-dump",
        "vr-shell",
        "vr-test-preflight",
    };
    const char* name = arg;
    if (name[0] == '-') {
        name++;
    }
    if (name[0] == '-') {
        name++;
    }
    for (const char* opt : k_Names) {
        const size_t n = strlen(opt);
        if (strncmp(name, opt, n) != 0) {
            continue;
        }
        return name[n] == '\0';
    }
    return false;
}

const char* GlobalCommandLineParser::earlyProbeAction(int argc, char* argv[])
{
    // 對齊 parse()：QCommandLineParser 把「-」開頭的字當選項（這個階段不認得的選項後面
    // 接的值會被當成位置參數，這裡同樣當成候選；上面三個會吃值的選項除外）、「--」之後全部是位置參數；位置參數
    // 依序比對已知動作（不分大小寫），第一個命中的決定動作。
    bool afterDoubleDash = false;
    for (int i = 1; i < argc; i++) {
        const char* arg = argv[i];
        if (arg == nullptr) {
            continue;
        }
        if (!afterDoubleDash && arg[0] == '-' && arg[1] != '\0') {
            if (strcmp(arg, "--") == 0) {
                afterDoubleDash = true;
            }
            // §REVIEW-1104：值若正好是 decode-bench 等探測動作，不能當成動作，否則 GUI 啟動會直接結束
            else if (optionValueIsNextArg(arg) && i + 1 < argc) {
                const char* next = argv[i + 1];
                if (next != nullptr && next[0] != '-') {
                    i++;
                }
            }
            continue;
        }
        for (const ActionEntry& entry : k_Actions) {
            if (qstricmp(arg, entry.name) == 0) {
                return entry.earlyProbe ? entry.name : nullptr;
            }
        }
    }
    return nullptr;
}

QuitCommandLineParser::QuitCommandLineParser()
{
}

QuitCommandLineParser::~QuitCommandLineParser()
{
}

void QuitCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Quit the currently running app on the given host."
    );
    parser.addPositionalArgument("quit", "quit running app");
    parser.addPositionalArgument("host", "Host computer name, UUID, or IP address", "<host>");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // This method will not return and terminates the process if --version or
    // --help is specified
    parser.handleHelpAndVersionOptions();

    // Verify that host has been provided
    auto posArgs = parser.positionalArguments();
    if (posArgs.length() < 2) {
        parser.showError("Host not provided");
    }
    m_Host = parser.positionalArguments().at(1);
}

QString QuitCommandLineParser::getHost() const
{
    return m_Host;
}

PairCommandLineParser::PairCommandLineParser()
{
}

PairCommandLineParser::~PairCommandLineParser()
{
}

void PairCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Pair with the specified host."
    );
    parser.addPositionalArgument("pair", "pair host");
    parser.addPositionalArgument("host", "Host computer name, UUID, or IP address", "<host>");
    parser.addValueOption("pin", "4 digit pairing PIN");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // This method will not return and terminates the process if --version or
    // --help is specified
    parser.handleHelpAndVersionOptions();

    // Verify that host has been provided
    auto posArgs = parser.positionalArguments();
    if (posArgs.length() < 2) {
        parser.showError("Host not provided");
    }
    m_Host = parser.positionalArguments().at(1);
    m_PredefinedPin = parser.value("pin");
    if (!m_PredefinedPin.isEmpty()) {
        // §REVIEW-1215 R050：選項說明是 4 digit PIN，只檢查長度會放進非數字（含控制字元）到配對流程
        bool allDigits = m_PredefinedPin.length() == 4;
        for (const QChar ch : m_PredefinedPin) {
            if (ch.unicode() < '0' || ch.unicode() > '9') {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) {
            parser.showError("PIN must be 4 digits");
        }
    }
}

QString PairCommandLineParser::getHost() const
{
    return m_Host;
}

QString PairCommandLineParser::getPredefinedPin() const
{
    return m_PredefinedPin;
}

StreamCommandLineParser::StreamCommandLineParser()
{
    m_WindowModeMap = {
        {"fullscreen", StreamingPreferences::WM_FULLSCREEN},
        {"windowed",   StreamingPreferences::WM_WINDOWED},
        {"borderless", StreamingPreferences::WM_FULLSCREEN_DESKTOP},
    };
    m_AudioConfigMap = {
        {"stereo",       StreamingPreferences::AC_STEREO},
        {"5.1-surround", StreamingPreferences::AC_51_SURROUND},
        {"7.1-surround", StreamingPreferences::AC_71_SURROUND},
    };
    m_VideoCodecMap = {
        {"auto",  StreamingPreferences::VCC_AUTO},
        {"H.264", StreamingPreferences::VCC_FORCE_H264},
        {"HEVC",  StreamingPreferences::VCC_FORCE_HEVC},
        {"AV1", StreamingPreferences::VCC_FORCE_AV1},
        {"PyroWave", StreamingPreferences::VCC_FORCE_PYROWAVE},
    };
    m_VideoDecoderMap = {
        {"auto",     StreamingPreferences::VDS_AUTO},
        {"software", StreamingPreferences::VDS_FORCE_SOFTWARE},
        {"hardware", StreamingPreferences::VDS_FORCE_HARDWARE},
    };
    m_CaptureSysKeysModeMap = {
        {"never",      StreamingPreferences::CSK_OFF},
        {"fullscreen", StreamingPreferences::CSK_FULLSCREEN},
        {"always",     StreamingPreferences::CSK_ALWAYS},
    };
    // §J.3.e.2.i — D3D11 vs Vulkan renderer.  CLI override added 2026-05-07
    // for benchmark scripts that need to force RS_VULKAN regardless of saved
    // user setting.
    m_RendererSelectionMap = {
        {"vulkan", StreamingPreferences::RS_VULKAN},
        {"d3d11",  StreamingPreferences::RS_D3D11},
    };
    // VipleStream §Q-DUP — MP-QUIC path mode. 舊字保留（自動捷徑不壞），但值只剩
    // 兩個真的有作用的：redundant＝3（每條路同時送），其餘（auto／min-rtt／
    // aggregate／ecf）＝0（一次走一條，斷了才切換）。
    m_QuicSchedulerMap = {
        {"auto",      0},
        {"min-rtt",   0},
        {"aggregate", 0},
        {"redundant", 3},
        {"ecf",       0},
    };
}

StreamCommandLineParser::~StreamCommandLineParser()
{
}

void StreamCommandLineParser::parse(const QStringList &args, StreamingPreferences *preferences)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Starts directly streaming a given app."
    );
    parser.addPositionalArgument("stream", "Start stream");

    // Add other arguments and options
    parser.addPositionalArgument("host", "Host computer name, UUID, or IP address", "<host>");
    parser.addPositionalArgument("app", "App to stream", "\"<app>\"");

    parser.addFlagOption("720",  "1280x720 resolution");
    parser.addFlagOption("1080", "1920x1080 resolution");
    parser.addFlagOption("1440", "2560x1440 resolution");
    parser.addFlagOption("4K", "3840x2160 resolution");
    parser.addValueOption("resolution", "custom <width>x<height> resolution, or 'auto' for this display's native resolution");
    parser.addToggleOption("vsync", "V-Sync");
    parser.addValueOption("fps", "FPS, or 'auto' for this display's refresh rate");
    parser.addValueOption("bitrate", "bitrate in Kbps");
    parser.addValueOption("packet-size", "video packet size");
    parser.addChoiceOption("display-mode", "display mode", m_WindowModeMap.keys());
    parser.addChoiceOption("audio-config", "audio config", m_AudioConfigMap.keys());
    parser.addToggleOption("multi-controller", "multiple controller support");
    parser.addToggleOption("quit-after", "quit app after session");
    parser.addToggleOption("absolute-mouse", "remote desktop optimized mouse control");
    parser.addToggleOption("mouse-buttons-swap", "left and right mouse buttons swap");
    parser.addToggleOption("touchscreen-trackpad", "touchscreen in trackpad mode");
    parser.addToggleOption("game-optimization", "game optimizations");
    parser.addToggleOption("audio-on-host", "audio on host PC");
    parser.addToggleOption("frame-pacing", "frame pacing");
    parser.addToggleOption("mute-on-focus-loss", "mute audio when Moonlight window loses focus");
    parser.addToggleOption("background-gamepad", "background gamepad input");
    parser.addToggleOption("reverse-scroll-direction", "inverted scroll direction");
    parser.addToggleOption("swap-gamepad-buttons", "swap A/B and X/Y gamepad buttons (Nintendo-style)");
    parser.addToggleOption("keep-awake", "prevent display sleep while streaming");
    parser.addToggleOption("performance-overlay", "show performance overlay");
    parser.addToggleOption("hdr", "HDR streaming");
    parser.addToggleOption("yuv444", "YUV 4:4:4 sampling, if supported");
    parser.addToggleOption("frame-interpolation", "frame interpolation");
    parser.addOption(QCommandLineOption("vk-triple", "Triple the frame rate with frame interpolation (needs 90 FPS or more)."));
    parser.addOption(QCommandLineOption("no-vk-triple", "Double the frame rate with frame interpolation."));
    // 任何值都收：以前還有 generic、nvidia、ncnn、rife、directml，舊捷徑帶著也要開得起來
    parser.addOption(QCommandLineOption("fruc-backend", "Select frame interpolation: server/server-ll "
                                                        "(server-ll = lower latency, may show more artifacts).", "fruc-backend"));
    parser.addObsoleteOption("fruc-quality", true);
    parser.addObsoleteOption("vk-nvof", false);
    parser.addObsoleteOption("no-vk-nvof", false);
    parser.addChoiceOption("renderer", "renderer selection (vulkan / d3d11)", m_RendererSelectionMap.keys());
    parser.addToggleOption("auto-bitrate", "adaptive bitrate for lossy networks");
    parser.addChoiceOption("capture-system-keys", "capture system key combos", m_CaptureSysKeysModeMap.keys());
    parser.addChoiceOption("video-codec", "video codec", m_VideoCodecMap.keys());
    parser.addChoiceOption("video-decoder", "video decoder", m_VideoDecoderMap.keys());

    // VipleStream §K — MP-QUIC opt-in (capability-gated by server's
    // <VipleStreamMPQUIC>1</...>). Hard-coded congestion control (BBR);
    // expose --quic-cc only if observation reveals BBR underperforming.
    parser.addToggleOption("quic", "MP-QUIC multipath transport");
    parser.addChoiceOption("quic-scheduler", "MP-QUIC path mode when there is more than one path: redundant sends on all paths at once (about twice the data); every other value is one path at a time",
                           m_QuicSchedulerMap.keys());

    // VipleStream 2.0 §VR（M1a）— PCVR 協定驗證。這些值只存在這次行程，
    // 不寫入 QSettings（見 StreamingPreferences 的 §VR 欄位註解）。
    parser.addChoiceOption("display-target", "display target", {"window", "xr-desktop", "pcvr"});
    parser.addValueOption("xr-runtime-json", "(dev) OpenXR runtime manifest for --display-target xr-desktop (in-process only)");
    parser.addValueOption("xr-dump-frame", "(dev) save the 300th XR video frame as PNG (longest side <= 1280) for --display-target xr-desktop");
    parser.addValueOption("xr-test-stall-ms", "(dev) drop video frames for N ms starting 20 s after the first XR frame (stale-state test)");
    parser.addValueOption("vr-gpu-priority", "(dev) PCVR: global priority of the XR Vulkan queue: default | high | realtime "
                                             "(falls back to default when the driver refuses). Not saved.");
    parser.addFlagOption("vr-fovea-single-layer", "(dev) PCVR with foveated encoding: restore one full-size image instead of a decoded-size periphery plus a centre layer (the pre-2.0.118 path; not saved)");
    parser.addFlagOption("vr-unwarp-rgb", "(dev) PCVR with foveated encoding: convert the decoded frame to an RGB image before restoring it (the pre-2.0.117 path; not saved)");
    parser.addValueOption("vr-fovea-tiles", "(dev) PCVR foveation as two images per eye (whole view + native crop at the gaze): off | small | medium | large. "
                                            "Overrides the size chosen in the settings for this session (off = the older warped foveation). Not saved.");
    parser.addFlagOption("vr-synthetic-gaze", "(dev) PCVR: send a synthetic gaze (saccades, pursuit, blinks) to the host instead of the tracked one, "
                                              "to exercise gaze-driven foveation with nobody wearing the headset. Not saved.");
    parser.addChoiceOption("vr-sharpen", "(dev) PCVR with gaze tiles: headset-side luma sharpening (not saved): "
                           "on = sharpen, luma fetched with 2 textureGather when the format allows it (default); "
                           "offset = sharpen with the 5-sample textureOffset fetch (A/B against on); "
                           "off = no sharpening at all, the neighbour fetch is skipped (real and synthesized frames); "
                           "blurry-synth = sharpen, but do not restore the detail synthesized frames lose to resampling (A/B against on)",
                           QStringList() << "on" << "offset" << "off" << "blurry-synth");
    parser.addChoiceOption("vr-yuv-direct", "(dev) PCVR without foveation: how the decoded picture is drawn (not saved): "
                           "on = one pass per eye straight from the YUV planes, real and synthesized frames (default); "
                           "off = the older libplacebo conversion through an RGB image; "
                           "ab = both in turn for 20 s each, with GPU times and a pixel check in the log; "
                           "quad = as on, but the chroma is shared inside each 2x2 pixel block",
                           QStringList() << "on" << "off" << "ab" << "quad");
    parser.addChoiceOption("vr-synth-timeline", "(dev) PCVR half rate with frame synthesis (not saved): on = every display refresh shows the picture whose "
                           "content time fits a steady timeline (default); off = the older rule, always the newest frame and then its synthesized half",
                           QStringList() << "on" << "off");
    parser.addValueOption("vr-unwarp-max", "(dev) PCVR with foveated encoding: largest scale of the restored image over the decoded one, 1.0-2.0 (default 2.0; not saved)");
    parser.addChoiceOption("vr-fovea-layers", "(dev) PCVR with gaze tiles: how the two image layers are given to the headset's compositor (not saved): "
                           "legacy = the whole view is a projection layer that keeps the eye positions it was rendered from; "
                           "pos = its eye positions are those at display time, so only rotation is reprojected, like the gaze quads (default); "
                           "quads = as pos, and the whole view is also drawn as quads on the same path as the gaze quads; "
                           "cycle = legacy, pos, quads in turn for 20 s each, with A, B or C shown at every change",
                           QStringList() << "legacy" << "pos" << "quads" << "cycle");
    parser.addValueOption("vr-test-pose-offset", "(dev) PCVR: shift the render pose given to the compositor by <x>,<y>,<z> metres (right, up, back in head "
                          "coordinates, each within +-1) - a known amount of reprojection while the headset does not move. Not saved.");
    parser.addValueOption("vr-synthetic-uplink-gap", "(dev) PCVR: hold the tracking samples back for <gap> ms out of every <period> ms and send them together "
                          "afterwards, in order - an uplink that stalls and then delivers late. Format <period>:<gap> in ms, "
                          "period 50-10000, gap 5-200 and shorter than the period (e.g. 230:50). Not saved.");
    parser.addValueOption("vr-synthetic-uplink-replay", "(dev) PCVR: replay the measured remote-uplink arrival pattern of tracking samples (not saved). "
                          "Format <a|b>[:<delay>] in ms; delay is the fixed base delay 0-40 (default 40). "
                          "Cannot be combined with --vr-synthetic-uplink-gap.");
    parser.addValueOption("vr-test-jitter", "(dev) PCVR arrival-jitter injection that delays each stream frame before it is rendered (not saved): "
                          "worn | light | early[=<baseUs>:<permille>] | scan=<maxUs> | wan[=<sigmaUs>:<stallMs>:<everyMs>] (delays the arrival "
                          "itself: spread plus stalls that end in a burst), optionally followed by "
                          ",shift=<startSec>:<us>:<durSec> and ,seed=<n>");
    parser.addValueOption("vr-test-synth-step", "(dev) PCVR frame synthesis: always project N refreshes ahead (1-5, not saved)");
    parser.addValueOption("vr-test-max-step", "(dev) PCVR frame synthesis: cap the timeline at N refreshes ahead (1-5, not saved)");
    parser.addValueOption("vr-dump-slots", "(dev) PCVR: record the left eye of every image handed to the headset: <path>[,<start sec>[,<count>]] "
                          "(default 25 s, 700 images; not saved). Order them with the .display.txt of --dump-bitstream");
    parser.addValueOption("vr-test-mv-late", "(dev) PCVR: make the host's motion vectors show up N microseconds late (0-20000, not saved)");
    parser.addValueOption("xr-test-pace", "(dev) pace the XR frame loop at N Hz (60-240) - SteamVR's null driver runs faster than the rate it reports");
    parser.addValueOption("xr-test-recenter-sec", "(dev) recenter the XR screen once N seconds after XR bring-up");
    parser.addFlagOption("xr-test-pointer", "(dev) synthetic XR pointer ray (4 s circle, trigger click at the top) instead of the controllers");
    parser.addFlagOption("vr-test-input", "(dev) PCVR: synthetic 8 s controller button sequence (A, B, trigger ramp, stick, grip, menu+trigger system combo) packed into 0x5506; poses still come from the runtime");
    parser.addFlagOption("vr-test-haptic", "(dev) PCVR: inject a local HAPTIC message every 3 s (alternating hands) through the VR_S2C path");
    parser.addValueOption("xr-test-keyboard", "(dev) open the XR virtual keyboard 5 s after the screen is placed and type this text with a synthetic ray");
    parser.addValueOption("xr-dump-keyboard", "(dev) save the XR virtual keyboard texture as PNG (longest side <= 1280)");
    parser.addChoiceOption("xr-test-fail", "(dev) XR failure injection: bringup (fail before /launch), loss (LOSS_PENDING 15 s in, rebuild succeeds), loss3 (loss, all rebuilds fail -> flat), exit (runtime exit 15 s in -> flat), gpuwedge (GPU wait timeout 15 s in -> wedged teardown)",
                           {"bringup", "loss", "loss3", "exit", "gpuwedge"});
    parser.addFlagOption("vr-emulate", "synthetic head/controller pose for PCVR (no XR runtime needed)");
    parser.addChoiceOption("vr-synthetic-motion", "synthetic pose motion for --vr-emulate and --vr-synthetic-hmd (tilt30yaw: dev, for the host vr_probe --mode predict; "
                           "fast: dev, head motion on the scale of actual play)",
                           {"still", "sine", "yaw30", "tilt30yaw", "fast"});
    parser.addFlagOption("vr-synthetic-hmd", "(dev) PCVR on a real XR runtime: send the --vr-synthetic-motion head pose instead of the tracked one, to exercise the "
                         "motion-dependent paths with nobody wearing the headset. The picture swings in the headset - do not wear it. Not saved.");
    parser.addFlagOption("vr-synthetic-hands", "(dev) PCVR: replace both controller poses with a synthetic swing in front of the head (buttons untouched), "
                         "so an unattended session has moving near objects in view. Works with --vr-emulate and on a real XR runtime. Not saved.");
    parser.addFlagOption("vr-synthetic-toss", "(dev) PCVR: the left hand repeats a ball toss every 2 s (hold the trigger, rise 40 cm in 0.4 s, release the "
                         "trigger at 1.84 m/s upwards); the host's vr_probe --mode toss records the hand velocity the game sees at the release. "
                         "Use after --vr-synthetic-hands, with --vr-synthetic-motion still. Not saved.");
    parser.addValueOption("vr-synthetic-menu-at", "(dev) PCVR: press the left MENU button for 150 ms this many seconds after tracking starts (0 = off). "
                          "The host maps it to the SteamVR system button, which only TOGGLES the SteamVR dashboard: it closes a dashboard that is open "
                          "(the usual state with nobody wearing the headset) and opens one that is closed. Closing it this way does not give the timing "
                          "of a worn session - to measure, disable the dashboard on the host instead. Needs an active left controller: always the case "
                          "with --vr-emulate; on a real XR runtime add --vr-synthetic-hands unless the controller is tracked. Not saved.");
    parser.addFlagOption("input-test-unreliable", "(dev) with --input-test: send relative mouse moves unreliably (no ACK wait) to compare input spacing. "
                         "Lost packets lose that bit of motion. Not saved.");
    parser.addFlagOption("input-test", "(dev) send a tiny relative mouse move (+1/-1 px, alternating) every 4 ms while streaming, "
                         "so the host's [VIPLE-INPUT10] line shows input packet spacing. Not saved.");
    parser.addValueOption("vr-synthetic-pad-test", "(dev) PCVR with --vr-emulate: starting this many seconds after tracking starts, play a fixed "
                          "button sequence for the host's Xbox controller mode (A, trigger + left stick, d-pad up + bumper, then both menu buttons "
                          "held 2.5 s, repeated three times over 20 s), to check the host's virtual pad unattended (0 = off). Not saved.");
    parser.addValueOption("vr-test-hz", "(dev) PCVR with --vr-emulate: ask the host to change the stream refresh rate mid-session on a schedule, "
                          "to check the host side of the automatic refresh-rate ladder without a headset. Comma-separated <Hz>@<seconds after "
                          "tracking starts>, for example 90@20,72@40,144@60 (60-240 Hz; the host refuses rates above the one the session started "
                          "with). The host's replies are logged as [VIPLE-VR-HZ]. Not saved.");
    parser.addValueOption("vr-test-panel-hz", "(dev) PCVR on a headset, automatic frame rate only: switch the headset panel's refresh rate "
                          "mid-session on a schedule, through the same steps as the automatic mode table (xrmodes.h), "
                          "with the table's own decisions turned off for the session. Comma-separated <Hz>@<seconds after the ladder is armed> "
                          "for that panel rate with one new frame per refresh, <Hz>s@<seconds> for that panel rate with the stream at half of it "
                          "(frame synthesis as in automatic mode), or floor@<seconds> for the session rate at half rate, for example "
                          "144s@20,90s@50,90@80,72@110,144@140. Logged as [VIPLE-VR-MODE] and [VIPLE-VR-HZ]. Not saved.");
    parser.addValueOption("vr-puppet", "(dev) PCVR with --vr-emulate, or on a real headset (do not wear it): the head and both controllers (pose, buttons, sticks) follow this text "
                          "file, re-read every 50 ms, to operate a VR game's menus unattended. See vrsynthetic.h for the format. Not saved.");
    parser.addValueOption("vr-fake-battery", "(dev) headset: pretend the battery is at this percentage (0-100) and not charging, to check the "
                          "low-battery icon and beeps (shown at 15% or less). Not saved.");
    parser.addValueOption("vr-low-battery-at", "(dev) headset: show the low-battery icon (and beep) at this percentage or less instead of 15%, "
                          "even while charging - to check how it looks. Not saved.");
    parser.addToggleOption("vr-10bit", "PCVR: ask the host for 10-bit HEVC (Main10, SDR) instead of 8-bit");
    parser.addToggleOption("vr-track-lock", "PCVR: lock the tracking samples to the display refresh and tune their phase from the measured latency");
    parser.addChoiceOption("vr-track-relock", "PCVR with --vr-track-lock: whether to search for the tracking phase again when part of the frames "
                           "start using the previous sample at the locked phase (this run only, the saved setting is not changed)",
                           {"on", "off"});
    parser.addToggleOption("vr-half-rate", "PCVR: run the game and the stream at half the headset refresh rate (the headset still displays at full rate)");
    parser.addToggleOption("vr-rate-auto", "PCVR at full rate: drop to half rate automatically while the network is unstable and go back when it recovers (default on)");
    parser.addChoiceOption("vr-dual-gpu", "PCVR: dual-GPU VR acceleration (auto = use both GPUs when the host has two suitable "
                           "ones and go back to one only when a problem is detected, on = always use both and change to one only if the game "
                           "cannot run with two or the picture is found to be wrong, off = always use one GPU; this run only, the saved "
                           "setting is not changed)",
                           {"auto", "on", "off"});
    parser.addToggleOption("vr-synth", "PCVR with --vr-half-rate: show a motion-extrapolated frame on the display refreshes that have no new stream frame");
    parser.addChoiceOption("vr-game-mv", "PCVR with --vr-synth: use the game's own motion vectors and depth for the extrapolated frame when the host "
                           "sends them (they are more accurate than the image block search); any failure falls back to the block search. "
                           "auto = ask only while frame synthesis is on (this run only, the saved setting is not changed); "
                           "nodepth = use the game's motion vectors but not its depth for object edges (A/B against M-MV3)",
                           {"auto", "off", "nodepth"});
    parser.addChoiceOption("vr-game-mv-hold", "(dev) PCVR with --vr-synth and --vr-game-mv: continue extrapolating re-sent game frames with the last "
                           "adopted game motion vectors when the game runs slower than the stream (default auto = on; off = disable for A/B; "
                           "this run only, the saved setting is not changed)",
                           {"auto", "off"});
    parser.addChoiceOption("vr-synth-mode", "PCVR with --vr-synth: select interpolation source (auto = server-assist "
                           "and game MV when available, server = prefer server-assist MV, local = client block search "
                           "only for A/B, game = game MV only; this run only, the saved setting is not changed)",
                           {"auto", "server", "local", "game"});
    parser.addValueOption("vr-foveation", "PCVR: foveated encoding - pixel density straight ahead as a percentage of uniform sampling "
                          "(100 = off, up to 250; the edges get fewer pixels, the stream size stays the same)");
    parser.addValueOption("vr-latch-delay", "PCVR: wait this many milliseconds (0-20) after the XR runtime wakes the frame loop before picking the "
                          "newest decoded frame, so each displayed frame is fresher (default 3). Saved.");
    parser.addChoiceOption("vr-latch-relatch", "PCVR: whether to re-check the newest frame right before the XR frame is submitted and, when a newer "
                           "one was released in between, show it with its own render pose (this run only, the saved setting is not "
                           "changed; no effect with --vr-synth)",
                           {"on", "off"});
    parser.addValueOption("vr-latch-wait", "PCVR: after --vr-latch-delay, wait up to this many milliseconds (0-1.0) for the stream frame that is due "
                          "on this display refresh when it has not arrived yet; the delay plus the wait never exceeds 6 ms "
                          "(this run only, the saved setting is not changed; no effect with --vr-synth; default 0)");
    parser.addValueOption("vr-latch-flight", "PCVR: after --vr-latch-delay, when a stream frame has already been handed to the GPU and is about "
                          "to finish, wait up to this many milliseconds (0-1.0) for it instead of showing the previous frame again. "
                          "Nothing in flight means no wait; works with --vr-synth; replaces --vr-latch-wait when both are set "
                          "(this run only, the saved setting is not changed; default 0)");
    parser.addValueOption("vr-latch-ab", "(dev) PCVR: switch the armed latch experiments on and off every this many seconds (0 = off, 20-600), "
                          "for a same-session comparison. Not saved.");
    parser.addChoiceOption("vr-repair-rtt", "PCVR multi-link: whether this client offers the repair rules that follow the measured round trip "
                           "(when to ask for lost packets again, how long to wait for them). They are used only when the host has "
                           "vr_multilink_repair_rtt enabled (this run only, the saved setting is not changed)",
                           {"on", "off"});
    parser.addValueOption("vr-repair-hold", "PCVR multi-link with the round-trip repair rules: the longest later packets may be held back while "
                          "re-sent packets are awaited, in milliseconds (8-100; 0 = automatic, follows the round trip up to 33; "
                          "a value below the measured median round trip plus 2 ms switches the repair off; "
                          "this run only, the saved setting is not changed)");
    parser.addValueOption("vr-repair-ab", "(dev) PCVR multi-link: switch between the current repair rules and the round-trip rules every this many "
                          "seconds (20-600, 0 = off), starting with the current rules, to compare them in one session. Not saved.");
    parser.addChoiceOption("vr-repair-idle", "(dev) PCVR multi-link with the round-trip repair rules: how long a block may go without a new packet "
                           "before its missing packets are reported - fixed (3 ms), frame (one frame interval), size (3 ms for small "
                           "blocks, one frame interval for the rest), learned (from the measured stalls), auto (size at 100 Hz and "
                           "above, fixed below). Not saved",
                           {"auto", "fixed", "frame", "size", "learned"});
    parser.addChoiceOption("vr-repair-ahead", "(dev) PCVR multi-link with the round-trip repair rules: whether frames that are missing entirely "
                           "behind the one being repaired are reported together with it (off is for comparison only). Not saved",
                           {"on", "off"});
    parser.addValueOption("vr-eye", "per-eye <width>x<height> for PCVR (default 2160x2160)");
    parser.addValueOption("vr-hz", "HMD refresh rate for PCVR (default: the highest rate the headset offers)");
    // §VR-EMU-FOV（dev）：模擬頭盔帶真頭盔的視野（不存設定）
    parser.addValueOption("vr-fov", "(dev) PCVR with --vr-emulate: per-eye field of view sent to the host, as eight tan x 10000 values "
                          "(left eye left,right,up,down then right eye) or 'frame' for the Steam Frame's measured view (default: 90 degrees). Not saved");
    // §VR-NETBENCH：設定頁「測試網路」開的子行程用（一階）。不寫回偏好設定
    parser.addValueOption("vr-netbench", "PCVR network test step: write the measurements (JSON) to this file and end the stream "
                          "after --vr-netbench-secs seconds. Preferences are not saved");
    parser.addValueOption("vr-netbench-secs", "PCVR network test step length in seconds (default 75)");
    parser.addValueOption("vr-inject-drop", "(dev) N: drop every Nth decoded frame to test VR frame pairing");
    parser.addValueOption("vr-inject-dec-stuck", "(dev) N: the decoder thread hangs on the Nth packet it submits (once), to test the stuck-decoder recovery");
    parser.addValueOption("vr-inject-loss", "(dev) N: inject a VR LOSS report every N seconds");
    parser.addFlagOption("vr-link-selftest", "(dev) PCVR multi-link: open a second link on the same network interface to exercise duplication and de-duplication. Not saved.");
    parser.addValueOption("vr-buffer-frames", "PCVR: hold this many extra frames on the headset (0, 1 or 2) to absorb network jitter, "
                                              "or auto = switch between 1 and 2 by observed repeats (default auto); "
                                              "each frame adds one display period of latency. Saved.");
    parser.addValueOption("vr-overscan", "(dev) PCVR: widen each eye's field of view by this many degrees on every side (0-10); "
                                         "the host renders the extra margin so head turns do not expose blank edges");
    // §VR-LAUNCHER：GUI 的 VR 模式以子行程串流，接管確認在 GUI 做完後帶這個旗標（不寫入設定）
    parser.addFlagOption("takeover", "take over the host even if another device is streaming from it (that device is disconnected)");
    parser.addFlagOption("xr-handback", "(internal) started by the headset VR interface: hand the headset back to it when the stream ends");
    parser.addValueOption("dev-logdrop-url", "(dev) this run only: override LogDrop endpoint (http://127.0.0.1 or http://localhost only)");
    parser.addFlagOption("no-xr-appkey", "(dev) Steam Frame: keep Steam's SteamAppId for OpenXR instead of switching to SteamVR's "
                                         "STEAMVR_APPKEY (slower VR start). Not saved");
    // §VR-HOST-ACTION：VR 介面為了主機上的 Steam 對話框開的串流（不寫入設定）
    parser.addFlagOption("vr-host-action", "(internal) started by the headset VR interface while Steam on the host waits for the user: "
                                           "do not stop because the host reports another app running; on the XR desktop, watch the "
                                           "host and end the stream once the game is ready");

    // VipleStream 2.0 §SF-PROBE（M2a）dev-only：把 decoder 實際收到的 bitstream 錄成
    // decode-bench 的樣本。值只存在 BitstreamDump 的行程內全域，絕不進 StreamingPreferences
    // （CLI 覆寫會在 session 開始時被 save() 寫回 QSettings，下次一般啟動就會一直錄）。
    parser.addOption(QCommandLineOption("dump-bitstream",
                                        "(dev) Record the bitstream fed to the video decoder to <path> "
                                        "(Annex-B for H.264/HEVC, IVF for AV1) for decode-bench.",
                                        "path"));

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // §CLI-NOPERSIST（2026-12-06）：從這裡到函式結尾改到的設定只用在這一場，save() 寫回套用前的值
    // （對應的 endCliOverrides 在函式最後）。--help／參數錯誤會直接結束行程，不會走到 save()
    preferences->beginCliOverrides();

    // Resolve display's width and height
    static QRegularExpression resolutionRexExp("^(720|1080|1440|4K|resolution)$");
    QStringList resoOptions = parser.optionNames().filter(resolutionRexExp);
    bool displaySet = !resoOptions.isEmpty();
    // §RES-BITRATE：套用 CLI 之前的值先記下來，save() 存的是這一份（CLI 的值只用在這一場）。
    // 同一個行程解析兩次時保留第一次記的值（那才是設定檔裡的）。
    const int savedWidth = preferences->cliPersist.resolution ? preferences->cliPersist.width : preferences->width;
    const int savedHeight = preferences->cliPersist.resolution ? preferences->cliPersist.height : preferences->height;
    const int savedFps = preferences->cliPersist.fps ? preferences->cliPersist.fpsValue : preferences->fps;
    const int savedBitrate = preferences->cliPersist.bitrate ? preferences->cliPersist.bitrateKbps : preferences->bitrateKbps;
    // §RES-BITRATE（第二輪審查 C06）：場次只認「存的值＝偏好組合的預設值」才跟著預設值走。CLI 只改 4:4:4／補幀／
    // vk-triple（不改解析度、fps）時，預設值變了、存的值沒跟著變，會被當成使用者的值。套用 CLI 之前先記下
    // 「原本是不是跟著預設值」，下面沒帶 --bitrate 時照這個決定要不要重算。
    const bool bitrateWasDefault = preferences->autoAdjustBitrate && preferences->bitrateLooksDefault();
    const bool savedYuv444 = preferences->enableYUV444;
    const bool savedFrameInterp = preferences->enableFrameInterpolation;
    const bool savedTriple = preferences->vkfrucEnableTriple;
    if (displaySet) {
        QString name = resoOptions.last();
        if (name == "720") {
            preferences->width  = 1280;
            preferences->height = 720;
        } else if (name == "1080") {
            preferences->width  = 1920;
            preferences->height = 1080;
        } else if (name == "1440") {
            preferences->width  = 2560;
            preferences->height = 1440;
        } else if (name == "4K") {
            preferences->width  = 3840;
            preferences->height = 2160;
        } else if (name == "resolution") {
            if (parser.value(name).compare("auto", Qt::CaseInsensitive) == 0) {
                // §H.4-AUTO：串流時依本機螢幕解析（Session::initialize）
                preferences->cliAutoResolution = 1;
            } else {
                auto resolution = parser.getResolutionOptionValue(name);
                // §REVIEW-1119：跟 StreamingPreferences 載入時一樣，超過 16384 或 0 不寫進設定。
                if (!inRange(resolution.first, 1, 16384) || !inRange(resolution.second, 1, 16384)) {
                    parser.showError(QString("Resolution must be within 1-16384 per dimension (got %1x%2)")
                                         .arg(resolution.first).arg(resolution.second));
                }
                preferences->width  = resolution.first;
                preferences->height = resolution.second;
            }
        }
        if (preferences->cliAutoResolution != 1) {
            preferences->cliAutoResolution = 0;  // 明確值優先於設定裡的「自動」（不存設定）
        }
    }

    // Resolve --fps option
    if (parser.isSet("fps")) {
        if (parser.value("fps").compare("auto", Qt::CaseInsensitive) == 0) {
            preferences->cliAutoFps = 1;
        } else {
            const int fpsValue = parser.getIntOption("fps");
            // §REVIEW-1104：fps ≤ 0 會先被存進設定，選顯示模式時 refresh_rate % fps 整數除以零
            if (fpsValue <= 0) {
                parser.showError(QString("FPS must be greater than 0 (got %1)").arg(fpsValue));
            }
            preferences->fps = fpsValue;
            preferences->cliAutoFps = 0;
            if (!inRange(preferences->fps, 10, 480)) {
                fprintf(stderr, "Warning: FPS is out of the supported range (10 - 480 FPS). Performance may suffer!\n");
            }
        }
    }

    // §REVIEW-1104：預設位元率會看 4:4:4 與補幀，這兩個旗標要在重算之前套用
    // Resolve --yuv444 and --no-yuv444 options
    preferences->enableYUV444 = parser.getToggleOptionValue("yuv444", preferences->enableYUV444);

    // Resolve --frame-interpolation and --no-frame-interpolation options
    preferences->enableFrameInterpolation = parser.getToggleOptionValue("frame-interpolation", preferences->enableFrameInterpolation);

    // §REVIEW-1104：預設位元率會看 vk-triple，要在重算之前套用
    preferences->vkfrucEnableTriple =
        parser.getToggleOptionValue("vk-triple", preferences->vkfrucEnableTriple);

    // Resolve --renderer option (override saved RS_D3D11 / RS_VULKAN).
    if (parser.isSet("renderer")) {
        preferences->rendererSelection = mapValue(m_RendererSelectionMap,
                                                   parser.getChoiceOptionValue("renderer"));
    }

    // Resolve --bitrate option
    bool bitrateRecomputed = false;
    if (parser.isSet("bitrate")) {
        preferences->bitrateKbps = parser.getIntOption("bitrate");
        preferences->bitrateFromCli = true;  // VipleStream M4a：VR session 的預設位元率不覆蓋明確指定的值
        if (!inRange(preferences->bitrateKbps, 500, 500000)) {
            fprintf(stderr, "Warning: Bitrate is out of the supported range (500 - 500000 Kbps). Performance may suffer!\n");
        }
    } else if (bitrateWasDefault &&
               (displaySet || parser.isSet("fps") ||
                preferences->enableYUV444 != savedYuv444 || preferences->enableFrameInterpolation != savedFrameInterp ||
                preferences->vkfrucEnableTriple != savedTriple)) {
        // 審查 11-21：只有碼率本來就跟著預設走，命令列改解析度／幀率才重算。
        // 手動設的碼率留在這一場，不能蓋成 getDefaultBitrate。
        // §RES-BITRATE（C06）：後半＝原本跟著預設值、CLI 只改了會影響預設碼率的開關
        preferences->bitrateKbps = preferences->getDefaultBitrate(
            preferences->width, preferences->height, preferences->fps,
            preferences->enableYUV444, preferences->enableFrameInterpolation);
        // §RES-BITRATE：場次依最終的串流解析度／fps 再算一次（Session::refreshSessionBitrate）
        preferences->bitrateDefaultFromCli = true;
        bitrateRecomputed = true;
    }
    // §RES-BITRATE：只有 CLI 真的改到的欄位才換成「存檔用舊值」
    if (preferences->width != savedWidth || preferences->height != savedHeight) {
        preferences->cliPersist.resolution = true;
        preferences->cliPersist.width = savedWidth;
        preferences->cliPersist.height = savedHeight;
    }
    if (preferences->fps != savedFps) {
        preferences->cliPersist.fps = true;
        preferences->cliPersist.fpsValue = savedFps;
    }
    // §RES-BITRATE（第三輪審查 C36／C40）：4:4:4、補幀、vk-triple 不在 cliPersist 裡，照 CLI 的新值存。
    // 原本跟著預設值、這次碼率是重算出來的：存回去的碼率要是「存回去的那一組」（舊的解析度／fps＋新的開關）的預設值，
    // 下次 bitrateLooksDefault() 才對得上；直接存 savedBitrate 會留下「4:4:4 開＋4:2:0 的碼率」，從此被當成使用者的值。
    // getDefaultBitrate 讀 triple 的來源和上面重算時同一份（這時已經是 CLI 的值，和存回去的一致）。
    // 使用者自訂的碼率（bitrateWasDefault 為否）照舊存原值
    // §CLI-NOPERSIST（2026-12-06）：現在 4:4:4、補幀、vk-triple 也由 end/beginCliOverrides 寫回原值；這裡算出的
    // persistBitrate 和原值不同時，那個鍵同樣被寫回原值（和寫回的舊開關一致）
    int persistBitrate = savedBitrate;
    if (bitrateRecomputed && bitrateWasDefault) {
        persistBitrate = preferences->getDefaultBitrate(savedWidth, savedHeight, savedFps, preferences->enableYUV444,
                                                        preferences->enableFrameInterpolation);
    }
    if (preferences->bitrateKbps != persistBitrate) {
        preferences->cliPersist.bitrate = true;
        preferences->cliPersist.bitrateKbps = persistBitrate;
    }
    else {
        preferences->cliPersist.bitrate = false;  // 這一場的碼率就是要存的值
    }

    // Resolve --packet-size option
    if (parser.isSet("packet-size")) {
        preferences->packetSize = parser.getIntOption("packet-size");
        if (preferences->packetSize < 1024) {
            parser.showError("Packet size must be greater than 1024 bytes");
        }
    }

    // Resolve --display option
    if (parser.isSet("display-mode")) {
        preferences->windowMode = mapValue(m_WindowModeMap, parser.getChoiceOptionValue("display-mode"));
    }

    // Resolve --vsync and --no-vsync options
    preferences->enableVsync = parser.getToggleOptionValue("vsync", preferences->enableVsync);

    // Resolve --audio-config option
    if (parser.isSet("audio-config")) {
        preferences->audioConfig = mapValue(m_AudioConfigMap, parser.getChoiceOptionValue("audio-config"));
    }

    // Resolve --multi-controller and --no-multi-controller options
    preferences->multiController = parser.getToggleOptionValue("multi-controller", preferences->multiController);

    // Resolve --quit-after and --no-quit-after options
    preferences->quitAppAfter = parser.getToggleOptionValue("quit-after", preferences->quitAppAfter);

    // Resolve --absolute-mouse and --no-absolute-mouse options
    preferences->absoluteMouseMode = parser.getToggleOptionValue("absolute-mouse", preferences->absoluteMouseMode);

    // Resolve --mouse-buttons-swap and --no-mouse-buttons-swap options
    preferences->swapMouseButtons = parser.getToggleOptionValue("mouse-buttons-swap", preferences->swapMouseButtons);

    // Resolve --touchscreen-trackpad and --no-touchscreen-trackpad options
    preferences->absoluteTouchMode = !parser.getToggleOptionValue("touchscreen-trackpad", !preferences->absoluteTouchMode);

    // Resolve --game-optimization and --no-game-optimization options
    preferences->gameOptimizations = parser.getToggleOptionValue("game-optimization", preferences->gameOptimizations);

    // Resolve --audio-on-host and --no-audio-on-host options
    preferences->playAudioOnHost = parser.getToggleOptionValue("audio-on-host", preferences->playAudioOnHost);

    // Resolve --frame-pacing and --no-frame-pacing options
    preferences->framePacing = parser.getToggleOptionValue("frame-pacing", preferences->framePacing);

    // Resolve --mute-on-focus-loss and --no-mute-on-focus-loss options
    preferences->muteOnFocusLoss = parser.getToggleOptionValue("mute-on-focus-loss", preferences->muteOnFocusLoss);

    // Resolve --background-gamepad and --no-background-gamepad options
    preferences->backgroundGamepad = parser.getToggleOptionValue("background-gamepad", preferences->backgroundGamepad);

    // Resolve --reverse-scroll-direction and --no-reverse-scroll-direction options
    preferences->reverseScrollDirection = parser.getToggleOptionValue("reverse-scroll-direction", preferences->reverseScrollDirection);

    // Resolve --swap-gamepad-buttons and --no-swap-gamepad-buttons options
    preferences->swapFaceButtons = parser.getToggleOptionValue("swap-gamepad-buttons", preferences->swapFaceButtons);

    // Resolve --keep-awake and --no-keep-awake options
    preferences->keepAwake = parser.getToggleOptionValue("keep-awake", preferences->keepAwake);

    // Resolve --performance-overlay and --no-performance-overlay options
    preferences->showPerformanceOverlay = parser.getToggleOptionValue("performance-overlay", preferences->showPerformanceOverlay);

    // Resolve --hdr and --no-hdr options
    preferences->enableHdr = parser.getToggleOptionValue("hdr", preferences->enableHdr);

    // Resolve --fruc-backend option
    if (parser.isSet("fruc-backend")) {
        const QString backend = parser.value("fruc-backend");
        const bool lowLatency = backend.compare("server-ll", Qt::CaseInsensitive) == 0;
        if (!lowLatency && backend.compare("server", Qt::CaseInsensitive) != 0) {
            parser.showMessage(QString("Warning: --fruc-backend %1 was removed; using frame interpolation").arg(backend),
                               CommandLineParser::Error);
        }
        preferences->frucBackend = lowLatency ? StreamingPreferences::FB_SERVER_ASSIST_LL
                                              : StreamingPreferences::FB_SERVER_ASSIST;
    }
    parser.warnIfObsolete("fruc-quality");
    parser.warnIfObsolete("vk-nvof");
    parser.warnIfObsolete("no-vk-nvof");

    // Resolve --auto-bitrate and --no-auto-bitrate options
    // §ABR-AUTO：這個旗標的說明一直是「依網路調整」，對應 adaptiveBitrate
    preferences->adaptiveBitrate = parser.getToggleOptionValue("auto-bitrate", preferences->adaptiveBitrate);

    // Resolve --capture-system-keys option
    if (parser.isSet("capture-system-keys")) {
        preferences->captureSysKeysMode = mapValue(m_CaptureSysKeysModeMap, parser.getChoiceOptionValue("capture-system-keys"));
    }

    // Resolve --video-codec option
    if (parser.isSet("video-codec")) {
        preferences->videoCodecConfig = mapValue(m_VideoCodecMap, parser.getChoiceOptionValue("video-codec"));
    }

    // Resolve --video-decoder option
    if (parser.isSet("video-decoder")) {
        preferences->videoDecoderSelection = mapValue(m_VideoDecoderMap, parser.getChoiceOptionValue("video-decoder"));
    }

    // VipleStream §K — Resolve --quic / --no-quic and --quic-scheduler.
    // session.cpp:2274 also requires m_Computer->isMpQuicCapable (i.e. host
    // advertised <VipleStreamMPQUIC>1) before flipping useQuicTransport in
    // the StreamConfig — so --quic on a vanilla Sunshine host is a no-op.
    preferences->enableMpQuic =
        parser.getToggleOptionValue("quic", preferences->enableMpQuic);
    if (parser.isSet("quic-scheduler")) {
        preferences->mpQuicScheduler =
            mapValue(m_QuicSchedulerMap, parser.getChoiceOptionValue("quic-scheduler"));
    }

    // VipleStream 2.0 §VR（M1a）
    if (parser.isSet("display-target")) {
        const QString dt = parser.getChoiceOptionValue("display-target");
        preferences->displayTarget =
            dt.compare("pcvr", Qt::CaseInsensitive) == 0 ? StreamingPreferences::DT_PCVR
            : dt.compare("xr-desktop", Qt::CaseInsensitive) == 0 ? StreamingPreferences::DT_XR_DESKTOP
                                                                  : StreamingPreferences::DT_WINDOW;
    }
    if (parser.isSet("xr-runtime-json")) {
        const QString path = parser.value("xr-runtime-json");
        if (path.isEmpty()) {
            parser.showError("xr-runtime-json requires a file path");
        }
        preferences->xrRuntimeJsonPath = QFileInfo(path).absoluteFilePath();
    }
    if (parser.isSet("xr-dump-frame")) {
        const QString path = parser.value("xr-dump-frame");
        if (path.isEmpty()) {
            parser.showError("xr-dump-frame requires a file path");
        }
        preferences->xrDumpFramePath = QFileInfo(path).absoluteFilePath();
    }
    if (parser.isSet("xr-test-stall-ms")) {
        bool ok = false;
        const int v = parser.value("xr-test-stall-ms").toInt(&ok);
        if (!ok || v < 0 || v > 600000) {
            parser.showError("xr-test-stall-ms must be 0..600000");
        }
        preferences->xrTestStallMs = v;
    }
    if (parser.isSet("vr-gpu-priority")) {
        const QString v = parser.value("vr-gpu-priority");
        if (v == QLatin1String("default")) {
            preferences->vrGpuPriority = 0;
        }
        else if (v == QLatin1String("high")) {
            preferences->vrGpuPriority = 1;
        }
        else if (v == QLatin1String("realtime")) {
            preferences->vrGpuPriority = 2;
        }
        else {
            parser.showError(QString("vr-gpu-priority must be default, high or realtime: %1").arg(v));
        }
    }
    if (parser.isSet("vr-fovea-single-layer")) {
        preferences->vrFovSingleLayer = true;  // §VR-FOVEA-LAYERS（dev）：A/B
    }
    if (parser.isSet("vr-unwarp-rgb")) {
        preferences->vrUnwarpRgb = true;  // §VR-UNWARP-YUV（dev）：A/B
    }
    if (parser.isSet("vr-fovea-tiles")) {
        // §VR-FOVEA-TILES（dev）：指定檔位（host 仍會檢查算圖尺寸夠不夠）
        const QString v = parser.value("vr-fovea-tiles").toLower();
        if (v == "off") {
            preferences->vrFoveaTilesReq = 0;
        }
        else if (v == "small") {
            preferences->vrFoveaTilesReq = 1;
        }
        else if (v == "medium") {
            preferences->vrFoveaTilesReq = 2;
        }
        else if (v == "large") {
            preferences->vrFoveaTilesReq = 3;
        }
        else {
            parser.showError(QString("vr-fovea-tiles must be off, small, medium or large: %1").arg(v));
        }
    }
    if (parser.isSet("vr-synthetic-gaze")) {
        preferences->vrSyntheticGaze = true;  // §VR-FOVEA-TILES（dev）
    }
    if (parser.isSet("vr-sharpen")) {
        // §SHARPEN-COST（dev）：頭盔端亮度銳化的 A/B（off 真的跳過鄰點取樣，量銳化本身的 GPU 與功耗）
        const QString v = parser.getChoiceOptionValue("vr-sharpen").toLower();
        preferences->vrSharpenMode = v == "blurry-synth" ? 3 : v == "off" ? 2 : v == "offset" ? 1 : 0;
    }
    if (parser.isSet("vr-yuv-direct")) {
        const QString v = parser.getChoiceOptionValue("vr-yuv-direct").toLower();
        xrdev::yuvDirect.store(v == "off" ? xrdev::YuvDirectOff : v == "ab" ? xrdev::YuvDirectAb
                               : v == "quad" ? xrdev::YuvDirectQuad : xrdev::YuvDirectOn, std::memory_order_relaxed);
    }
    if (parser.isSet("vr-test-synth-step")) {
        xrdev::testSynthStep.store(std::clamp(parser.value("vr-test-synth-step").toInt(), 0, 5), std::memory_order_relaxed);
    }
    if (parser.isSet("vr-test-max-step")) {
        xrtl::maxStep.store(std::clamp(parser.value("vr-test-max-step").toInt(), 1, xrtl::kMaxStep), std::memory_order_relaxed);
    }
    if (parser.isSet("vr-dump-slots")) {
        const QStringList v = parser.value("vr-dump-slots").split(QLatin1Char(','));
        xrdev::slotDumpPath = QFileInfo(v.value(0)).absoluteFilePath().toStdString();
        xrdev::slotDumpStartSec = v.size() > 1 ? std::clamp(v[1].toInt(), 1, 600) : 25;
        xrdev::slotDumpCount = v.size() > 2 ? std::clamp(v[2].toInt(), 1, 1500) : 700;
    }
    if (parser.isSet("vr-test-mv-late")) {
        vrgamemv::Ring::instance().setTestLateUs(std::min(parser.value("vr-test-mv-late").toUInt(), 20000u));
    }
    if (parser.isSet("xr-test-pace")) {
        const int hz = parser.value("xr-test-pace").toInt();
        xrdev::testPaceHz.store(hz >= 60 && hz <= 240 ? hz : 0, std::memory_order_relaxed);
    }
    if (parser.isSet("vr-synth-timeline")) {
        xrdev::synthTimeline.store(parser.getChoiceOptionValue("vr-synth-timeline").toLower() != "off", std::memory_order_relaxed);
    }
    if (parser.isSet("vr-unwarp-max")) {
        // §VR-UNWARP-MAX（dev）：量「還原後的影像有多大」對頭盔功耗的影響（11-10：2.0 倍比關掉注視點多約 4 W）
        bool ok = false;
        const double v = parser.value("vr-unwarp-max").toDouble(&ok);
        // §REVIEW-1215 SV-R050：toDouble 接受 "nan"，而 NaN 的 < 與 > 都是 false；改成 !(範圍內) 才擋得住
        if (!ok || !(v >= 1.0 && v <= 2.0)) {
            parser.showError(QString("vr-unwarp-max must be within 1.0-2.0: %1").arg(parser.value("vr-unwarp-max")));
        }
        preferences->vrUnwarpMax = v;
    }
    if (parser.isSet("vr-fovea-layers")) {
        const QString mode = parser.getChoiceOptionValue("vr-fovea-layers").toLower();
        if (mode == "cycle") {
            xrdev::cycleSec.store(20, std::memory_order_relaxed);
        }
        else {
            xrdev::layersMode.store(mode == "legacy" ? 0 : (mode == "pos" ? 1 : 2), std::memory_order_relaxed);
        }
    }
    if (parser.isSet("vr-test-pose-offset")) {
        // dev：格式在這裡就檢查（寫錯不可以默默變成不平移）
        const QString spec = parser.value("vr-test-pose-offset");
        const QStringList parts = spec.split(',');
        bool ok[3] = {false, false, false};
        float v[3] = {0.0f, 0.0f, 0.0f};
        for (int i = 0; i < 3 && i < parts.size(); i++) {
            v[i] = parts.at(i).trimmed().toFloat(&ok[i]);
        }
        // §REVIEW-1215 SV-R050：同上，NaN 要擋
        if (parts.size() != 3 || !ok[0] || !ok[1] || !ok[2] || !(std::fabs(v[0]) <= 1.0f) || !(std::fabs(v[1]) <= 1.0f) || !(std::fabs(v[2]) <= 1.0f)) {
            parser.showError(QString("vr-test-pose-offset: expected <x>,<y>,<z> in metres, each within +-1 (got '%1')").arg(spec));
        }
        xrdev::poseOffsetX.store(v[0], std::memory_order_relaxed);
        xrdev::poseOffsetY.store(v[1], std::memory_order_relaxed);
        xrdev::poseOffsetZ.store(v[2], std::memory_order_relaxed);
    }
    if (parser.isSet("vr-synthetic-uplink-replay")) {
        // dev：格式在這裡就檢查（寫錯不可以默默變成不注入）；實際的放行在 tracking 送出執行緒
        if (parser.isSet("vr-synthetic-uplink-gap")) {
            parser.showError(QString("vr-synthetic-uplink-replay cannot be combined with vr-synthetic-uplink-gap"));
        }
        const QString spec = parser.value("vr-synthetic-uplink-replay");
        const std::string raw = spec.toStdString();
        vr_uplink_replay::Config config;
        if (!vr_uplink_replay::parseSpec(raw, &config)) {
            parser.showError(QString("vr-synthetic-uplink-replay: expected <a|b>[:<delay>] with delay 0-40 ms (got '%1')").arg(spec));
        }
        VrTrackingSender::setUplinkReplay(config.sequence, config.delayMs);
    }
    if (parser.isSet("vr-synthetic-uplink-gap")) {
        // dev：格式在這裡就檢查（寫錯不可以默默變成不注入）；實際的動作在 tracking 送出執行緒
        const QString spec = parser.value("vr-synthetic-uplink-gap");
        const QStringList parts = spec.split(':');
        bool okPeriod = false, okGap = false;
        const int periodMs = parts.value(0).toInt(&okPeriod);
        const int gapMs = parts.value(1).toInt(&okGap);
        if (parts.size() != 2 || !okPeriod || !okGap || periodMs < 50 || periodMs > 10000 || gapMs < 5 || gapMs > 200 || gapMs >= periodMs) {
            parser.showError(QString("vr-synthetic-uplink-gap: expected <period>:<gap> in ms, period 50-10000, gap 5-200 and shorter than the period (got '%1')").arg(spec));
        }
        VrTrackingSender::setUplinkGapTest(periodMs, gapMs);
    }
    if (parser.isSet("vr-test-jitter")) {
        // §VR-LDIAG（dev）：格式在這裡就檢查（寫錯不可以默默變成不注入）；實際的延後在 XrVideo 的影像 render thread
        const QString spec = parser.value("vr-test-jitter");
        xrlatch::Jitter jitter;
        std::string jitterErr;
        if (spec.isEmpty() || !jitter.configure(spec.toStdString(), &jitterErr)) {
            parser.showError(QString("vr-test-jitter: %1 (got '%2')")
                                 .arg(spec.isEmpty() ? QString("a spec is required") : QString::fromStdString(jitterErr), spec));
        }
        preferences->vrTestJitter = spec;
    }
    if (parser.isSet("xr-test-recenter-sec")) {
        bool ok = false;
        const int v = parser.value("xr-test-recenter-sec").toInt(&ok);
        if (!ok || v < 0 || v > 3600) {
            parser.showError("xr-test-recenter-sec must be 0..3600");
        }
        preferences->xrTestRecenterSec = v;
    }
    if (parser.isSet("xr-test-keyboard")) {
        preferences->xrTestKeyboard = parser.value("xr-test-keyboard");
    }
    if (parser.isSet("xr-dump-keyboard")) {
        const QString path = parser.value("xr-dump-keyboard");
        if (path.isEmpty()) {
            parser.showError("xr-dump-keyboard requires a file path");
        }
        preferences->xrDumpKeyboardPath = QFileInfo(path).absoluteFilePath();
    }
    if (parser.isSet("xr-test-pointer")) {
        preferences->xrTestPointer = true;
    }
    if (parser.isSet("vr-test-input")) {
        preferences->vrTestInput = true;
    }
    if (parser.isSet("vr-test-haptic")) {
        preferences->vrTestHaptic = true;
    }
    if (parser.isSet("xr-test-fail")) {
        preferences->xrTestFail = parser.getChoiceOptionValue("xr-test-fail").toLower();
    }
#ifndef HAVE_OPENXR
    if (preferences->displayTarget == StreamingPreferences::DT_XR_DESKTOP) {
        fprintf(stderr, "Warning: --display-target xr-desktop needs an OpenXR build (CONFIG+=openxr); "
                        "the stream will use a flat window.\n");
    }
#endif
    preferences->vrEmulate = parser.isSet("vr-emulate");
    if (parser.isSet("vr-synthetic-motion")) {
        const QString motion = parser.getChoiceOptionValue("vr-synthetic-motion").toLower();
        preferences->vrSyntheticMotion = motion == "still" ? 0 : (motion == "yaw30" ? 2 : (motion == "tilt30yaw" ? 3 : (motion == "fast" ? 4 : 1)));
    }
    preferences->vrSyntheticHmd = parser.isSet("vr-synthetic-hmd");
    preferences->vrSyntheticHands = parser.isSet("vr-synthetic-hands");
    preferences->vrSyntheticToss = parser.isSet("vr-synthetic-toss");
    if (parser.isSet("vr-synthetic-menu-at")) {
        bool ok = false;
        const double sec = parser.value("vr-synthetic-menu-at").toDouble(&ok);
        if (!ok || !(sec >= 0.0 && sec <= 3600.0)) {
            parser.showError(QString("vr-synthetic-menu-at must be a number of seconds within 0-3600 (0 = off): %1").arg(parser.value("vr-synthetic-menu-at")));
        }
        preferences->vrSyntheticMenuAtSec = sec;
    }
    if (parser.isSet("vr-fake-battery")) {
        bool ok = false;
        const int pct = parser.value("vr-fake-battery").toInt(&ok);
        if (!ok || pct < 0 || pct > 100) {
            parser.showError(QString("vr-fake-battery must be 0-100: %1").arg(parser.value("vr-fake-battery")));
        }
        preferences->vrFakeBatteryPct = pct;
    }
    if (parser.isSet("vr-low-battery-at")) {
        bool ok = false;
        const int pct = parser.value("vr-low-battery-at").toInt(&ok);
        if (!ok || pct < 0 || pct > 100) {
            parser.showError(QString("vr-low-battery-at must be 0-100: %1").arg(parser.value("vr-low-battery-at")));
        }
        preferences->vrLowBatteryAtPct = pct;
    }
    if (parser.isSet("input-test")) {
        preferences->inputTest = true;
    }
    if (parser.isSet("input-test-unreliable")) {
        preferences->inputTestUnreliable = true;
    }
    if (parser.isSet("vr-synthetic-pad-test")) {
        bool ok = false;
        const double sec = parser.value("vr-synthetic-pad-test").toDouble(&ok);
        if (!ok || !(sec >= 0.0 && sec <= 3600.0)) {
            parser.showError(QString("vr-synthetic-pad-test must be a number of seconds within 0-3600 (0 = off): %1").arg(parser.value("vr-synthetic-pad-test")));
        }
        preferences->vrSyntheticPadTestSec = sec;
    }
    if (parser.isSet("vr-puppet")) {
        preferences->vrPuppetFile = parser.value("vr-puppet");
    }
    if (parser.isSet("vr-test-hz")) {
        // §VR-RATE-HZ（dev）：<Hz>@<秒>，逗號分隔
        const QString plan = parser.value("vr-test-hz");
        const QStringList items = plan.split(QLatin1Char(','), Qt::SkipEmptyParts);
        bool planOk = !items.isEmpty() && items.size() <= 32;
        for (const QString& item : items) {
            const QStringList kv = item.split(QLatin1Char('@'));
            bool hzOk = false, secOk = false;
            const int hz = kv.size() == 2 ? kv[0].toInt(&hzOk) : 0;
            const double sec = kv.size() == 2 ? kv[1].toDouble(&secOk) : -1.0;
            planOk = planOk && hzOk && secOk && hz >= 60 && hz <= 240 && sec >= 3.0 && sec <= 3600.0;
        }
        if (!planOk) {
            parser.showError(QString("vr-test-hz must be a comma-separated list of <Hz>@<seconds>, 60-240 Hz and 3-3600 s, "
                                     "for example 90@20,72@40,144@60: %1").arg(plan));
        }
        preferences->vrTestHz = plan;
    }
    if (parser.isSet("vr-test-panel-hz")) {
        // §VR-RATE-HZ-SETTING（dev）：<Hz>@<秒> 或 floor@<秒>，逗號分隔
        const QString plan = parser.value("vr-test-panel-hz");
        const QStringList items = plan.split(QLatin1Char(','), Qt::SkipEmptyParts);
        bool planOk = !items.isEmpty() && items.size() <= 32;
        for (const QString& item : items) {
            const QStringList kv = item.split(QLatin1Char('@'));
            bool hzOk = false, secOk = false;
            const int hz = kv.size() == 2 ? kv[0].toInt(&hzOk) : 0;
            const double sec = kv.size() == 2 ? kv[1].toDouble(&secOk) : -1.0;
            const bool floorStep = kv.size() == 2 && kv[0] == QLatin1String("floor");
            // §VR-MODES（dev）：<Hz>s＝面板換到這個更新率之後串流半速（補幀照自動的規則開），例如 120s＝面板 120／串流 60
            int halfHz = 0;
            bool halfOk = false;
            if (kv.size() == 2 && kv[0].endsWith(QLatin1Char('s'))) {
                halfHz = kv[0].left(kv[0].size() - 1).toInt(&halfOk);
            }
            planOk = planOk && secOk && sec >= 5.0 && sec <= 3600.0 &&
                     (floorStep || (hzOk && hz >= 72 && hz <= 240) || (halfOk && halfHz >= 90 && halfHz <= 240));
        }
        if (!planOk) {
            parser.showError(QString("vr-test-panel-hz must be a comma-separated list of <Hz>@<seconds> or floor@<seconds>, 72-240 Hz and "
                                     "5-3600 s, for example 90@30,72@70,floor@110,144@160: %1").arg(plan));
        }
        preferences->vrTestPanelHz = plan;
    }
    preferences->vrHalfRate = parser.getToggleOptionValue("vr-half-rate", preferences->vrHalfRate);
    preferences->vrRateAuto = parser.getToggleOptionValue("vr-rate-auto", preferences->vrRateAuto);
    if (parser.isSet("vr-dual-gpu")) {
        const QString mode = parser.getChoiceOptionValue("vr-dual-gpu").toLower();
        preferences->vrDualGpuMode = (mode == "on") ? 1 : (mode == "off" ? 2 : 0);
    }
    preferences->vr10Bit = parser.getToggleOptionValue("vr-10bit", preferences->vr10Bit);
    preferences->vrTrackLock = parser.getToggleOptionValue("vr-track-lock", preferences->vrTrackLock);
    if (parser.isSet("vr-track-relock")) {
        // §VR-TRACK-RELOCK：只覆寫這一次（不改 vrTrackRelock，session 開始時存檔的仍是原本的設定）
        preferences->cliTrackRelock = parser.getChoiceOptionValue("vr-track-relock").compare("on", Qt::CaseInsensitive) == 0 ? 1 : 0;
    }
    preferences->vrSynth = parser.getToggleOptionValue("vr-synth", preferences->vrSynth);
    if (parser.isSet("vr-game-mv")) {
        // §VR-GAME-MV：只覆寫這一次（不寫入設定檔）
        const QString gm = parser.getChoiceOptionValue("vr-game-mv");
        preferences->vrGameMv = gm.compare("off", Qt::CaseInsensitive) == 0 ? 0 : (gm.compare("nodepth", Qt::CaseInsensitive) == 0 ? 2 : 1);
    }
    if (parser.isSet("vr-game-mv-hold")) {
        // §VR-GAMEMV-HOLD（dev）：只覆寫這一次（不寫入設定檔）
        preferences->vrGameMvHold = parser.getChoiceOptionValue("vr-game-mv-hold").compare("off", Qt::CaseInsensitive) != 0;
    }
    if (parser.isSet("vr-synth-mode")) {
        const QString sm = parser.getChoiceOptionValue("vr-synth-mode").toLower();
        preferences->vrSynthMode = (sm == "server") ? 1 : (sm == "local" ? 2 : (sm == "game" ? 3 : 0));
    }
    if (parser.isSet("vr-foveation")) {
        bool ok = false;
        const int pct = parser.value("vr-foveation").toInt(&ok);
        if (!ok || pct < 100 || pct > 250) {
            parser.showError(QString("vr-foveation must be a percentage within 100-250: %1").arg(parser.value("vr-foveation")));
        }
        preferences->vrFoveation = pct;
    }
    if (parser.isSet("vr-latch-delay")) {
        bool ok = false;
        const double ms = parser.value("vr-latch-delay").toDouble(&ok);
        if (!ok || !(ms >= 0.0 && ms <= 20.0)) {  // §REVIEW-1215 SV-R050：同上，NaN 要擋
            parser.showError(QString("vr-latch-delay must be a number of milliseconds within 0-20: %1").arg(parser.value("vr-latch-delay")));
        }
        preferences->vrLatchDelayMs = ms;
    }
    if (parser.isSet("vr-latch-relatch")) {
        // §VR-LATCH-RELATCH：只覆寫這一次（不改 vrLatchRelatch）
        preferences->cliLatchRelatch = parser.getChoiceOptionValue("vr-latch-relatch").compare("on", Qt::CaseInsensitive) == 0 ? 1 : 0;
    }
    if (parser.isSet("vr-latch-wait")) {
        // §VR-LATCH-WAIT：只覆寫這一次（不改 vrLatchWaitMs）
        bool ok = false;
        const double ms = parser.value("vr-latch-wait").toDouble(&ok);
        if (!ok || !(ms >= 0.0 && ms <= 1.0)) {
            parser.showError(QString("vr-latch-wait must be a number of milliseconds within 0-1.0: %1").arg(parser.value("vr-latch-wait")));
        }
        preferences->cliLatchWaitMs = ms;
    }
    if (parser.isSet("vr-latch-flight")) {
        // §VR-LATCH-FLIGHT：只覆寫這一次（不改 vrLatchFlightMs）。0＝這一場不等，即使保存的設定有開
        bool ok = false;
        const double ms = parser.value("vr-latch-flight").toDouble(&ok);
        if (!ok || !(ms >= 0.0 && ms <= 1.0)) {
            parser.showError(QString("vr-latch-flight must be a number of milliseconds within 0-1.0: %1").arg(parser.value("vr-latch-flight")));
        }
        preferences->cliLatchFlightMs = ms;
    }
    if (parser.isSet("vr-latch-ab")) {
        // §VR-LATCH A/B：只覆寫這一次（不改 vrLatchAbSec）。0＝這一場不切換，即使保存的設定有開
        bool ok = false;
        const int sec = parser.value("vr-latch-ab").toInt(&ok);
        if (!ok || !(sec == 0 || (sec >= 20 && sec <= 600))) {
            parser.showError(QString("vr-latch-ab must be 0 (off) or a number of seconds within 20-600: %1").arg(parser.value("vr-latch-ab")));
        }
        preferences->cliLatchAbSec = sec;
    }
    if (parser.isSet("vr-repair-rtt")) {
        // §VR-REPAIR-RTT：只覆寫這一次（不改 vrRepairRtt）
        preferences->cliRepairRtt = parser.getChoiceOptionValue("vr-repair-rtt").compare("on", Qt::CaseInsensitive) == 0 ? 1 : 0;
    }
    if (parser.isSet("vr-repair-hold")) {
        // 只覆寫這一次（不改 vrRepairHoldMs）。0＝這一場用自動的上限
        bool ok = false;
        const int ms = parser.value("vr-repair-hold").toInt(&ok);
        if (!ok || !(ms == 0 || (ms >= 8 && ms <= 100))) {
            parser.showError(QString("vr-repair-hold must be 0 (automatic) or a number of milliseconds within 8-100: %1").arg(parser.value("vr-repair-hold")));
        }
        preferences->cliRepairHoldMs = ms;
    }
    if (parser.isSet("vr-repair-ab")) {
        bool ok = false;
        const int sec = parser.value("vr-repair-ab").toInt(&ok);
        if (!ok || !(sec == 0 || (sec >= 20 && sec <= 600))) {
            parser.showError(QString("vr-repair-ab must be 0 (off) or a number of seconds within 20-600: %1").arg(parser.value("vr-repair-ab")));
        }
        preferences->cliRepairAbSec = sec;
    }
    if (parser.isSet("vr-repair-idle")) {
        const QString idle = parser.getChoiceOptionValue("vr-repair-idle").toLower();
        preferences->cliRepairIdle = idle == "fixed" ? VRRR_IDLE_FIXED3 :
                                     idle == "frame" ? VRRR_IDLE_FRAME :
                                     idle == "size" ? VRRR_IDLE_SIZE :
                                     idle == "learned" ? VRRR_IDLE_LEARNED : VRRR_IDLE_AUTO;
    }
    if (parser.isSet("vr-repair-ahead")) {
        preferences->cliRepairNoAhead = parser.getChoiceOptionValue("vr-repair-ahead").compare("off", Qt::CaseInsensitive) == 0;
    }
    if (parser.isSet("vr-eye")) {
        auto eye = parser.getResolutionOptionValue("vr-eye");
        if (!inRange(eye.first, VIPLE_VR_EYE_DIM_MIN, VIPLE_VR_EYE_DIM_MAX) ||
                !inRange(eye.second, VIPLE_VR_EYE_DIM_MIN, VIPLE_VR_EYE_DIM_MAX)) {
            parser.showError(QString("vr-eye must be within %1-%2 per dimension")
                                 .arg(VIPLE_VR_EYE_DIM_MIN).arg(VIPLE_VR_EYE_DIM_MAX));
        }
        preferences->vrEyeWidth = eye.first;
        preferences->vrEyeHeight = eye.second;
    }
    if (parser.isSet("vr-netbench")) {
        const QString path = parser.value("vr-netbench");
        // §REVIEW-1119：空路徑會讓測試靜默不啟用。非法秒數原本被夾成 30，打錯字看不出來。
        if (path.isEmpty()) {
            parser.showError("vr-netbench requires a file path");
        }
        NetBench::config().resultPath = QFileInfo(path).absoluteFilePath();
        if (parser.isSet("vr-netbench-secs")) {
            NetBench::config().seconds = getBoundedIntOption(parser, "vr-netbench-secs", 30, 600);
        }
    }
    if (parser.isSet("vr-fov")) {
        const QString v = parser.value("vr-fov").trimmed().toLower();
        std::array<int, 8> fov {};
        if (v == "frame") {
            // 2026-11-30 真頭盔（Steam Frame）場次 server log 的 vrFov
            fov = {18806, 13490, 12975, 19646, 13418, 18947, 13227, 19220};
        }
        else {
            const QStringList parts = v.split(',');
            bool ok = parts.size() == 8;
            for (int i = 0; ok && i < 8; i++) {
                fov[i] = parts[i].trimmed().toInt(&ok);
                ok = ok && fov[i] >= 100 && fov[i] <= 100000;
            }
            if (!ok) {
                parser.showError(QString("vr-fov must be 'frame' or eight tan x 10000 values within 100-100000: %1").arg(v));
            }
        }
        VrLaunchConfig::emuFovOverride() = fov;
    }
    if (parser.isSet("vr-hz")) {
        preferences->vrRefreshHz = parser.getIntOption("vr-hz");
        if (!inRange(preferences->vrRefreshHz, VIPLE_VR_HZ_MIN, VIPLE_VR_HZ_MAX)) {
            parser.showError(QString("vr-hz must be within %1-%2").arg(VIPLE_VR_HZ_MIN).arg(VIPLE_VR_HZ_MAX));
        }
    }
    if (parser.isSet("vr-inject-drop")) {
        preferences->vrInjectDropEvery = parser.getIntOption("vr-inject-drop");
    }
    if (parser.isSet("vr-inject-dec-stuck")) {
        preferences->vrInjectDecStuckAt = parser.getIntOption("vr-inject-dec-stuck");
    }
    if (parser.isSet("vr-inject-loss")) {
        preferences->vrInjectLossSec = parser.getIntOption("vr-inject-loss");
    }
    if (parser.isSet("vr-link-selftest")) {
        preferences->vrLinkSelftest = true;
    }
    if (parser.isSet("vr-buffer-frames")) {
        const QString v = parser.value("vr-buffer-frames");
        if (v.compare("auto", Qt::CaseInsensitive) == 0) {
            preferences->vrBufferAuto = true;
            if (preferences->vrBufferFrames <= 0) {
                preferences->vrBufferFrames = 1;
            }
        }
        else {
            bool ok = false;
            const int n = v.toInt(&ok);
            if (!ok || n < 0 || n > 2) {
                parser.showError(QString("vr-buffer-frames must be auto, 0, 1 or 2: %1").arg(v));
            }
            preferences->vrBufferFrames = n;
            preferences->vrBufferAuto = false;
        }
    }
    if (parser.isSet("vr-overscan")) {
        bool ok = false;
        const double deg = parser.value("vr-overscan").toDouble(&ok);
        if (!ok || !(deg >= 0.0 && deg <= 10.0)) {  // §REVIEW-1215 SV-R050：同上，NaN 要擋
            parser.showError(QString("vr-overscan must be a number of degrees within 0-10: %1").arg(parser.value("vr-overscan")));
        }
        preferences->vrOverscanDeg = deg;
    }
#ifndef HAVE_OPENXR
    if (preferences->displayTarget == StreamingPreferences::DT_PCVR && !preferences->vrEmulate) {
        fprintf(stderr, "Warning: --display-target pcvr needs --vr-emulate in this build (no OpenXR); "
                        "the stream will fall back to a flat window.\n");
    }
#endif

    // This method will not return and terminates the process if --version or
    // --help is specified
    parser.handleHelpAndVersionOptions();

    // Verify that both host and app has been provided
    auto posArgs = parser.positionalArguments();
    if (posArgs.length() < 2) {
        parser.showError("Host not provided");
    }
    m_Host = parser.positionalArguments().at(1);

    if (posArgs.length() < 3) {
        parser.showError("App not provided");
    }
    m_AppName = parser.positionalArguments().at(2);
    m_Takeover = parser.isSet("takeover");
    m_XrHandBack = parser.isSet("xr-handback");
    if (parser.isSet("dev-logdrop-url")) {
        const QString url = parser.value("dev-logdrop-url").trimmed();
        if (!isLoopbackHttpUrl(url)) {
            parser.showError(QString("dev-logdrop-url: only http://127.0.0.1 or http://localhost is allowed (got '%1')").arg(url));
        }
        devLogdropUrlStorage() = url;
    }
    m_VrHostAction = parser.isSet("vr-host-action");

    // §CLI-NOPERSIST：命令列對設定的改動到此為止（見上面的 beginCliOverrides）
    preferences->endCliOverrides();

    // §SF-PROBE（M2a）：參數都驗過、確定要串流才開啟 dump（session 開始前）。
    if (parser.isSet("dump-bitstream")) {
        const QString dumpPath = parser.value("dump-bitstream");
        if (dumpPath.isEmpty()) {
            parser.showError("dump-bitstream requires a file path");
        }
        BitstreamDump::setPath(QFileInfo(dumpPath).absoluteFilePath());
    }
}

QString StreamCommandLineParser::getHost() const
{
    return m_Host;
}

QString StreamCommandLineParser::getAppName() const
{
    return m_AppName;
}

bool StreamCommandLineParser::isTakeover() const
{
    return m_Takeover;
}

ListCommandLineParser::ListCommandLineParser()
{
}

ListCommandLineParser::~ListCommandLineParser()
{
}

void ListCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "List the available apps on the given host."
    );
    parser.addPositionalArgument("list", "list available apps");
    parser.addPositionalArgument("host", "Host computer name, UUID, or IP address", "<host>");

    parser.addFlagOption("csv",     "Print as CSV with additional information");
    parser.addFlagOption("verbose", "Displays additional information");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();


    m_PrintCSV = parser.isSet("csv");
    m_Verbose = parser.isSet("verbose");

    // This method will not return and terminates the process if --version or
    // --help is specified
    parser.handleHelpAndVersionOptions();

    // Verify that host has been provided
    auto posArgs = parser.positionalArguments();
    if (posArgs.length() < 2) {
        parser.showError("Host not provided");
    }
    m_Host = parser.positionalArguments().at(1);
}

QString ListCommandLineParser::getHost() const
{
    return m_Host;
}

bool ListCommandLineParser::isPrintCSV() const
{
    return m_PrintCSV;
}

bool ListCommandLineParser::isVerbose() const
{
    return m_Verbose;
}

void PlayCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Plays a video file or URL in the headset (VR video mode).\n"
        "Formats: auto, flat, flat-sbs, flat-tb, 180-mono, 180-sbs, 180-tb, 360-mono, 360-sbs, 360-tb.");
    parser.addPositionalArgument("play", "play a video in the headset");
    parser.addPositionalArgument("source", "local file path or URL", "<file-or-url>");
    parser.addValueOption("vr-format", "picture format (auto|flat|flat-sbs|flat-tb|180-sbs|360-mono|...)");
    parser.addValueOption("start", "start position in seconds");
    parser.addValueOption("volume", "volume (0-200, percent)");
    parser.addChoiceOption("screen", "screen size", {"s", "m", "l"});
    parser.addValueOption("audio-url", "separate audio URL (sites that serve audio and video separately)");
    parser.addValueOption("title", "title shown on the control bar");
    parser.addFlagOption("no-hw-decode", "always decode in software");
    parser.addFlagOption("xr-handback", "(internal) started by the headset VR interface: hand the headset back to it when playback ends");
    parser.addFlagOption("no-xr-appkey", "(dev) Steam Frame: keep Steam's SteamAppId for OpenXR instead of switching to SteamVR's "
                                         "STEAMVR_APPKEY (slower VR start). Not saved");
    parser.addValueOption("user-agent", "HTTP user agent");
    parser.addValueOption("http-headers", "extra HTTP headers (\"Key: value\\r\\n...\")");
    parser.addValueOption("duration", "(dev) stop after N seconds");
    parser.addFlagOption("no-xr", "(dev) run the whole pipeline without XR on a simulated 120 Hz display");
    parser.addFlagOption("saved-pc", "(dev) the URL is a video shared by a paired PC in the saved list: use that pairing, as if it was opened from the library");
    parser.addValueOption("test-script", "(dev) scripted controls: \"<sec>:<cmd>[=<value>],...\"");
    parser.addValueOption("dump-panel", "(dev) save the first control-bar image as PNG");
    parser.addValueOption("xr-dump-frame", "(dev) save the 300th video frame as PNG");
    parser.addFlagOption("xr-test-pointer", "(dev) synthetic XR pointer ray");
    parser.addValueOption("xr-runtime-json", "(dev) OpenXR runtime manifest (in-process only)");
    parser.addValueOption("trace-frames", "(dev) log the scheduling of the first N submitted frames");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }
    parser.handleUnknownOptions();
    parser.handleHelpAndVersionOptions();

    const QStringList pos = parser.positionalArguments();
    if (pos.length() < 2) {
        parser.showError("Usage: play <file-or-url>");
    }
    source = pos.at(1);
    // §REVIEW-1119：空字串不是檔案也不是網址。這裡不轉絕對路徑，來源可以是 https。
    if (source.isEmpty()) {
        parser.showError("Usage: play <file-or-url>");
    }
    if (parser.isSet("vr-format")) {
        format = parser.value("vr-format");
    }
    if (parser.isSet("start")) {
        bool ok = false;
        const double v = parser.value("start").toDouble(&ok);
        // §REVIEW-1119：非數字會變成 0。inf 或過大的秒數在 seek 轉成 int64 時間戳時是未定義行為。
        if (!ok || !std::isfinite(v) || v < 0.0 || v > 1.0e7) {
            parser.showError(QString("start must be a finite number of seconds within 0-10000000: %1").arg(parser.value("start")));
        }
        startSec = v;
    }
    if (parser.isSet("volume")) {
        volume = getBoundedIntOption(parser, "volume", 0, 200) / 100.0f;
    }
    if (parser.isSet("screen")) {
        // §REVIEW-1215 SV-R050：選項驗證不分大小寫，比對前先轉小寫（原本 --screen L 會默默變成中）
        const QString v = parser.getChoiceOptionValue("screen").toLower();
        screenPreset = v == QLatin1String("s") ? 0 : (v == QLatin1String("l") ? 2 : 1);
    }
    audioSource = parser.value("audio-url");
    title = parser.value("title");
    hwDecode = !parser.isSet("no-hw-decode");
    xrHandBack = parser.isSet("xr-handback");
    userAgent = parser.value("user-agent");
    httpHeaders = parser.value("http-headers").replace(QLatin1String("\\r\\n"), QLatin1String("\r\n"));
    if (parser.isSet("duration")) {
        durationSec = getBoundedIntOption(parser, "duration", 0, 864000);
    }
    noXr = parser.isSet("no-xr");
    savedPc = parser.isSet("saved-pc");
    testScript = parser.value("test-script");
    if (parser.isSet("dump-panel")) {
        const QString path = parser.value("dump-panel");
        if (path.isEmpty()) {
            parser.showError("dump-panel requires a file path");
        }
        dumpPanelPath = QFileInfo(path).absoluteFilePath();
    }
    if (parser.isSet("xr-dump-frame")) {
        const QString path = parser.value("xr-dump-frame");
        if (path.isEmpty()) {
            parser.showError("xr-dump-frame requires a file path");
        }
        dumpFramePath = QFileInfo(path).absoluteFilePath();
    }
    testPointer = parser.isSet("xr-test-pointer");
    if (parser.isSet("trace-frames")) {
        traceFrames = getBoundedIntOption(parser, "trace-frames", 0, 100000);
    }
    if (parser.isSet("xr-runtime-json")) {
        const QString path = parser.value("xr-runtime-json");
        if (path.isEmpty()) {
            parser.showError("xr-runtime-json requires a file path");
        }
        xrRuntimeJson = QFileInfo(path).absoluteFilePath();
    }
}

void XrToastPreviewCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Render a headset toast image to PNG (dev-only)."
    );
    parser.addPositionalArgument("xr-toast-preview", "render a headset toast PNG");
    parser.addPositionalArgument("out_png", "output PNG file path", "<out.png>");
    parser.addPositionalArgument("text", "toast text to render", "<text>");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();
    parser.handleHelpAndVersionOptions();

    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.length() < 3) {
        parser.showError("Usage: xr-toast-preview <out.png> <text>");
    }
    rejectExtraPositionals(parser, 3);
    m_OutPath = posArgs.at(1);
    m_Text = posArgs.at(2);
    if (m_OutPath.isEmpty()) {
        parser.showError("Usage: xr-toast-preview <out.png> <text>");
    }
}

void XrStatusPreviewCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Render the headset stream status panel (several states x every language) to PNG and report texts that do not fit (dev-only)."
    );
    parser.addPositionalArgument("xr-status-preview", "render the headset stream status panel to PNG");
    parser.addPositionalArgument("out_dir", "output directory (created if missing)", "<out_dir>");

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();
    parser.handleHelpAndVersionOptions();

    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.length() < 2 || posArgs.at(1).isEmpty()) {
        parser.showError("Usage: xr-status-preview <out_dir>");
    }
    rejectExtraPositionals(parser, 2);
    m_OutDir = posArgs.at(1);
}

// §SF-PROBE（M2a）：--json 的共用處理（相對路徑以目前目錄解析成絕對路徑，結尾印的就是實際位置）。
static QString getJsonPathOption(const CommandLineParser& parser)
{
    if (!parser.isSet("json")) {
        return QString();
    }
    const QString path = parser.value("json");
    if (path.isEmpty()) {
        parser.showError("json requires a file path");
    }
    return QFileInfo(path).absoluteFilePath();
}

// VipleStream 2.0 §SF-PROBE（M2a）— xr-probe
void XrProbeCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Probe the OpenXR runtime (Steam Frame bring-up).\n"
        "Loads the OpenXR loader, creates an XrInstance, queries extensions, the HMD\n"
        "system, the stereo view configuration and the Vulkan requirements, then\n"
        "destroys the instance. With --session it then creates a Vulkan device and an\n"
        "XrSession, runs the frame loop for --duration seconds (a gray loading quad)\n"
        "and reports the highest session state, frame count, missed frames, refresh\n"
        "rate, per-eye FOV and reference spaces. A summary goes to stdout; the full\n"
        "result is written as JSON (its path is printed on stderr).\n"
        "\n"
        "Exit codes: 0 runtime loaded (and, with --session, frames were submitted),\n"
        "1 command line error, 10 not built with OpenXR, 13 no usable runtime,\n"
        "14 runtime error (session failed), 15 JSON write failed."
    );
    parser.addPositionalArgument("xr-probe", "probe the OpenXR runtime");
    parser.addOption(QCommandLineOption("session",
                                        "Also create an XrSession and run the frame loop (session state, refresh rate, FOV, reference spaces)."));
    parser.addOption(QCommandLineOption("duration",
                                        "Seconds to run the frame loop with --session (default 10, 1-600).",
                                        "seconds"));
    parser.addOption(QCommandLineOption("xr-runtime-json",
                                        "(dev) Load the runtime from this manifest (sets XR_RUNTIME_JSON inside this process only).",
                                        "path"));
    parser.addOption(QCommandLineOption("loader-debug",
                                        "(dev) Print OpenXR loader diagnostics to stderr (XR_LOADER_DEBUG=all inside this process only)."));
    parser.addOption(QCommandLineOption("selftest-ray",
                                        "Only run the XR pointer math self-test (ray vs quad/cylinder, UV round trip, One-Euro); "
                                        "no runtime needed. Exit 0 all pass, 14 on failure."));
    parser.addOption(QCommandLineOption("selftest-latch",
                                        "Only run the PCVR latch statistics self-test (frame classification on scripted sequences, "
                                        "the --vr-test-jitter generator); no runtime and no OpenXR build needed. "
                                        "Exit 0 all pass, 14 on failure."));
    parser.addOption(QCommandLineOption("json",
                                        "Write the JSON report to <path> (default: probe-xr-probe-<ms>-<pid>.json in the log directory).",
                                        "path"));

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // 指定 --version 或 --help 時，這個呼叫會直接結束行程、不會返回
    parser.handleHelpAndVersionOptions();

    rejectExtraPositionals(parser, 1);

    m_Options.session = parser.isSet("session");
    if (parser.isSet("duration")) {
        bool ok = false;
        const int d = parser.value("duration").toInt(&ok);
        if (!ok || d < 1 || d > 600) {
            parser.showError("duration must be an integer between 1 and 600");
        }
        m_Options.durationSec = d;
    }
    m_Options.loaderDebug = parser.isSet("loader-debug");
    m_Options.selftestRay = parser.isSet("selftest-ray");
    m_Options.selftestLatch = parser.isSet("selftest-latch");
    if (m_Options.selftestRay && m_Options.selftestLatch) {
        parser.showError("selftest-ray and selftest-latch cannot be combined");
    }
    if (parser.isSet("xr-runtime-json")) {
        const QString path = parser.value("xr-runtime-json");
        if (path.isEmpty()) {
            parser.showError("xr-runtime-json requires a file path");
        }
        m_Options.runtimeJson = QFileInfo(path).absoluteFilePath();
    }
    m_Options.jsonPath = getJsonPathOption(parser);
}

const XrProbeOptions& XrProbeCommandLineParser::options() const
{
    return m_Options;
}

// VipleStream 2.0 §SF-PROBE（M2a）— v4l2-probe
void V4l2ProbeCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Probe V4L2 stateful (memory-to-memory) video decoders (Steam Frame bring-up).\n"
        "Lists /dev/video* and, for every m2m decoder, its formats, frame sizes,\n"
        "profile/level controls and minimum buffer counts. --header-test submits a\n"
        "720p test frame, reads the capture format after SOURCE_CHANGE and waits for\n"
        "the first decoded frame (this briefly uses the hardware decoder). A summary\n"
        "goes to stdout; the full result is written as JSON (its path is printed on\n"
        "stderr).\n"
        "\n"
        "Exit codes: 0 at least one m2m decoder, 1 command line error, 10 not a Linux\n"
        "build, 13 no m2m decoder visible, 14 runtime error, 15 JSON write failed."
    );
    parser.addPositionalArgument("v4l2-probe", "probe V4L2 decoders");
    parser.addOption(QCommandLineOption("device",
                                        "Probe only this device node, e.g. /dev/video0 (default: every /dev/video*).",
                                        "path"));
    parser.addChoiceOption("header-test", "codec(s) for the header test", {"h264", "hevc", "all"});
    parser.addOption(QCommandLineOption("expbuf",
                                        "During --header-test, also test VIDIOC_EXPBUF on the capture buffers."));
    parser.addOption(QCommandLineOption("json",
                                        "Write the JSON report to <path> (default: probe-v4l2-probe-<ms>-<pid>.json in the log directory).",
                                        "path"));

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // 指定 --version 或 --help 時，這個呼叫會直接結束行程、不會返回
    parser.handleHelpAndVersionOptions();

    rejectExtraPositionals(parser, 1);

    if (parser.isSet("device")) {
        m_Options.device = parser.value("device");
        if (m_Options.device.isEmpty()) {
            parser.showError("device requires a device node path");
        }
    }
    if (parser.isSet("header-test")) {
        m_Options.headerTest = parser.getChoiceOptionValue("header-test").toLower();
    }
    m_Options.expbuf = parser.isSet("expbuf");
    if (m_Options.expbuf && m_Options.headerTest.isEmpty()) {
        parser.showError("expbuf only applies together with --header-test");
    }
    m_Options.jsonPath = getJsonPathOption(parser);
}

const V4l2ProbeOptions& V4l2ProbeCommandLineParser::options() const
{
    return m_Options;
}

// VipleStream 2.0 §SF-PROBE（M2a）— decode-bench
void DecodeBenchCommandLineParser::parse(const QStringList &args)
{
    CommandLineParser parser;
    parser.setupCommonOptions();
    parser.setApplicationDescription(
        "\n"
        "Benchmark a video decoder on a recorded bitstream (dev; Steam Frame PoC-3/3b/3c/4).\n"
        "The decoder is configured exactly like a streaming session. Record samples with\n"
        "\"stream --dump-bitstream <path>\". A summary goes to stdout; the full result is\n"
        "written as JSON (its path is printed on stderr).\n"
        "\n"
        "Exit codes: 0 done, 1 command line error, 10 not built with FFmpeg,\n"
        "11 input file unreadable or malformed, 13 the requested decoder cannot be\n"
        "opened, 14 decoding failed, 15 JSON write failed."
    );
    parser.addPositionalArgument("decode-bench", "benchmark a video decoder");
    parser.addPositionalArgument("file",
                                 "Annex-B H.264/HEVC (.h264 .264 .h265 .265 .hevc) or AV1 IVF (.ivf) bitstream",
                                 "<file>");
    // h265 是 hevc 的別名（decode-bench 內部會正規化）
    parser.addChoiceOption("codec", "bitstream codec (default auto = from the file extension)",
                           {"auto", "h264", "hevc", "h265", "av1"});
    parser.addOption(QCommandLineOption("decoder",
                                        "Decoder: auto (default), sw, an FFmpeg decoder name such as hevc_v4l2m2m, "
                                        "or hwaccel:<type> such as hwaccel:vaapi.",
                                        "decoder"));
    parser.addChoiceOption("out", "output frames (default drm_prime; sw = system memory)",
                           {"drm_prime", "sw"});
    parser.addOption(QCommandLineOption("fps",
                                        "Submit input at N frames per second like a stream (default 0: as fast as possible).",
                                        "N"));
    parser.addOption(QCommandLineOption("frames",
                                        "Decode at most N frames per pass (default 0: the whole file).",
                                        "N"));
    parser.addOption(QCommandLineOption("loop", "Decode the file N times (default 1).", "N"));
    parser.addOption(QCommandLineOption("warmup",
                                        "Leave the first N frames out of the statistics (default 0).",
                                        "N"));
    parser.addOption(QCommandLineOption("capture-buffers",
                                        "v4l2m2m capture buffer count (default: same as a streaming session).",
                                        "N"));
    parser.addOption(QCommandLineOption("output-buffers",
                                        "v4l2m2m output buffer count (default: same as a streaming session).",
                                        "N"));
    parser.addOption(QCommandLineOption("hold",
                                        "Keep every decoded frame referenced for N more frames (renderer/GPU hold).",
                                        "N"));
    // 單數寫法（--drop-frame／--corrupt-frame）也收：decode-bench 的交接說明與文件草稿用的是單數。
    // 幀號是檔內的第 k 幀（0 起算），--loop 時每一輪都套用（decodebench.cpp）。
    parser.addOption(QCommandLineOption(QStringList{QStringLiteral("drop-frames"), QStringLiteral("drop-frame")},
                                        "Do not submit these frame numbers (numbered within the file, applied on every loop), "
                                        "e.g. 100,200-204 (recovery test).",
                                        "list"));
    parser.addOption(QCommandLineOption("drop-every", "Drop every Nth frame (recovery test).", "N"));
    parser.addOption(QCommandLineOption(QStringList{QStringLiteral("corrupt-frames"), QStringLiteral("corrupt-frame")},
                                        "Flip bytes in the middle of these frames before submitting them, e.g. 100,300.",
                                        "list"));
    parser.addOption(QCommandLineOption("flush-on-error", "Call avcodec_flush_buffers() after a decode error."));
    parser.addOption(QCommandLineOption("compare-sw",
                                        "Also decode the file with the software decoder and report per-frame luma PSNR."));
    parser.addOption(QCommandLineOption("map-vulkan",
                                        "Map every frame into Vulkan through libplacebo and time it (libplacebo builds only)."));
    parser.addOption(QCommandLineOption("verbose", "Raise FFmpeg logging to debug."));
    parser.addOption(QCommandLineOption("json",
                                        "Write the JSON report to <path> (default: probe-decode-bench-<ms>-<pid>.json in the log directory).",
                                        "path"));

    if (!parser.parse(args)) {
        parser.showError(parser.errorText());
    }

    parser.handleUnknownOptions();

    // 指定 --version 或 --help 時，這個呼叫會直接結束行程、不會返回
    parser.handleHelpAndVersionOptions();

    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.size() < 2) {
        parser.showError("Input file not provided");
    }
    rejectExtraPositionals(parser, 2);
    m_Options.file = QFileInfo(posArgs.at(1)).absoluteFilePath();

    if (parser.isSet("codec")) {
        m_Options.codec = parser.getChoiceOptionValue("codec").toLower();
    }
    if (parser.isSet("decoder")) {
        m_Options.decoder = parser.value("decoder").trimmed();
        if (m_Options.decoder.isEmpty()) {
            parser.showError("decoder requires a value");
        }
    }
    if (parser.isSet("out")) {
        m_Options.out = parser.getChoiceOptionValue("out").toLower();
    }
    if (parser.isSet("fps")) {
        m_Options.fps = getBoundedIntOption(parser, "fps", 0, 1000);
    }
    if (parser.isSet("frames")) {
        m_Options.frames = getBoundedIntOption(parser, "frames", 0, 100000000);
    }
    if (parser.isSet("loop")) {
        m_Options.loop = getBoundedIntOption(parser, "loop", 1, 100000);
    }
    if (parser.isSet("warmup")) {
        m_Options.warmup = getBoundedIntOption(parser, "warmup", 0, 100000000);
    }
    // FFmpeg v4l2m2m 的 num_capture_buffers／num_output_buffers 下限都是 2。
    if (parser.isSet("capture-buffers")) {
        m_Options.captureBuffers = getBoundedIntOption(parser, "capture-buffers", 2, 256);
    }
    if (parser.isSet("output-buffers")) {
        m_Options.outputBuffers = getBoundedIntOption(parser, "output-buffers", 2, 256);
    }
    if (parser.isSet("hold")) {
        m_Options.hold = getBoundedIntOption(parser, "hold", 0, 64);
    }
    if (parser.isSet("drop-frames") && !parseFrameList(parser.value("drop-frames"), m_Options.dropFrames)) {
        parser.showError(QString("Invalid drop-frames list: %1 (expected e.g. 100,200-204)").arg(parser.value("drop-frames")));
    }
    if (parser.isSet("drop-every")) {
        m_Options.dropEvery = getBoundedIntOption(parser, "drop-every", 0, 100000000);
        if (m_Options.dropEvery == 1) {
            parser.showError("drop-every must be 0 (off) or at least 2");
        }
    }
    if (parser.isSet("corrupt-frames") && !parseFrameList(parser.value("corrupt-frames"), m_Options.corruptFrames)) {
        parser.showError(QString("Invalid corrupt-frames list: %1 (expected e.g. 100,300)").arg(parser.value("corrupt-frames")));
    }
    m_Options.flushOnError = parser.isSet("flush-on-error");
    m_Options.compareSw = parser.isSet("compare-sw");
    m_Options.mapVulkan = parser.isSet("map-vulkan");
    m_Options.verbose = parser.isSet("verbose");
    m_Options.jsonPath = getJsonPathOption(parser);
}

const DecodeBenchOptions& DecodeBenchCommandLineParser::options() const
{
    return m_Options;
}
