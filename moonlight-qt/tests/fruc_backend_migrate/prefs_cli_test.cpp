// 真的 StreamingPreferences 與 StreamCommandLineParser：
//   1. 舊設定檔載入 → 搬移 → 存檔 → 再載入，值不再變、舊鍵清掉
//   2. 舊捷徑帶著的補幀參數都收得下（結束碼不是 1），有拿掉的就在 stderr 印一行警告
// 命令列剖析出錯時會直接結束行程，所以每個情境都由這支程式再開一次自己來跑（--child）。
// 設定一律用 INI 放在暫存目錄，不碰登錄檔裡真正的設定。
#include "backend/sfenv.h"
#include "backend/xrshell.h"
#include "cli/commandlineparser.h"
#include "settings/streamingpreferences.h"
#include "streaming/video/bitstreamdump.h"
#include "streaming/vr/vrlaunchparams.h"
#include "streaming/vr/vrtracking.h"
#include "utils.h"

#include <QCoreApplication>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>

#include <cstdio>

// 測不到的相依：視窗環境探測、VR 與傾印參數的落點
bool SfEnv::isSteamFrame() { return false; }
bool XrShell::parseSpec(const QString&, Config*, QString*) { return false; }
void BitstreamDump::setPath(const QString&) {}
void VrTrackingSender::setUplinkGapTest(int, int) {}
void VrTrackingSender::setUplinkReplay(vr_uplink_replay::Sequence, int) {}
std::array<int, 8>& VrLaunchConfig::emuFovOverride()
{
    static std::array<int, 8> fov{};
    return fov;
}

namespace WMUtils {
bool isRunningX11() { return false; }
bool isRunningWayland() { return false; }
bool isRunningWindowManager() { return true; }
bool isRunningDesktopEnvironment() { return true; }
bool isGpuSlow() { return false; }
bool isEglZink() { return false; }
}

void Utils::logDevEnvOverride(const char*) {}

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void useSettingsIn(const QString& dir)
{
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir);
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, dir + QStringLiteral("/system"));
}

// 子行程：剖析一次、存檔、印出結果
static int runChild(const QStringList& args)
{
    useSettingsIn(args.at(2));
    StreamingPreferences* prefs = StreamingPreferences::get();
    const QString mode = args.at(3);
    if (mode == QLatin1String("cli")) {
        StreamCommandLineParser parser;
        parser.parse(QStringList{args.at(0), QStringLiteral("stream"), QStringLiteral("host"), QStringLiteral("app")} + args.mid(4), prefs);
    }
    printf("RESULT interp=%d backend=%d triple=%d bitrate=%d looksDefault=%d\n", prefs->enableFrameInterpolation ? 1 : 0,
           static_cast<int>(prefs->frucBackend), prefs->vkfrucEnableTriple ? 1 : 0, prefs->bitrateKbps,
           prefs->bitrateLooksDefault() ? 1 : 0);
    if (mode == QLatin1String("save")) {
        prefs->save();
    }
    return 0;
}

struct Run {
    int exitCode = -1;
    QString out;     // 結果那一行
    QString err;
    QString stdoutText;
};

static Run runSelf(const QString& dir, const QString& mode, const QStringList& args = {})
{
    QProcess p;
    p.start(QCoreApplication::applicationFilePath(), QStringList{QStringLiteral("--child"), dir, mode} + args);
    Run r;
    if (p.waitForFinished(30000) && p.exitStatus() == QProcess::NormalExit) {
        r.exitCode = p.exitCode();
    }
    r.err = QString::fromLocal8Bit(p.readAllStandardError());
    r.stdoutText = QString::fromLocal8Bit(p.readAllStandardOutput());
    const QStringList lines = r.stdoutText.split('\n');
    for (const QString& line : lines) {
        if (line.startsWith(QLatin1String("RESULT "))) {
            r.out = line.mid(7).trimmed();
        }
    }
    return r;
}

static void expect(const char* what, const Run& r, const QString& out, const QString& warning)
{
    g_checks++;
    QStringList warnings;
    for (const QString& line : r.err.split('\n')) {
        if (line.contains(QLatin1String("Warning:"))) {
            warnings << line.trimmed();
        }
    }
    if (r.exitCode != 0 || r.out != out || warnings.join('|') != warning) {
        printf("FAIL %s: exit %d\n  got  %s [%s]\n  want %s [%s]\n%s\n", what, r.exitCode, qPrintable(r.out),
               qPrintable(warnings.join('|')), qPrintable(out), qPrintable(warning), qPrintable(r.err));
        g_failures++;
    }
}

static void writeSettings(const QString& dir, const QVariantMap& values)
{
    QSettings s(QSettings::IniFormat, QSettings::UserScope, QCoreApplication::organizationName(), QCoreApplication::applicationName());
    s.clear();
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        s.setValue(it.key(), it.value());
    }
    s.sync();
    CHECK(s.fileName().startsWith(dir));
}

static void testSettings(const QString& dir)
{
    struct Case {
        const char* name;
        int backend, renderer;  // renderer：0 Vulkan、1 D3D11、2 自動
        bool interp, triple, passive;
        int bitrate;
        bool autoAdjust;
        const char* want;
    };
    const Case cases[] = {
        {"generic, default bitrate", 0, 2, true, false, false, 23000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"generic, unused 3x", 0, 1, true, true, false, 23000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"nvof, custom bitrate", 1, 1, true, false, false, 60000, false, "interp=1 backend=4 triple=0 bitrate=60000 looksDefault=0"},
        {"directml", 2, 2, true, false, false, 23000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"ncnn", 3, 2, true, false, false, 23000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"vulkan 3x", 0, 0, true, true, false, 15000, true, "interp=1 backend=4 triple=1 bitrate=15000 looksDefault=1"},
        {"vulkan passive, default", 0, 0, true, false, true, 28000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"vulkan passive, dragged", 0, 0, true, false, true, 28000, false, "interp=1 backend=4 triple=0 bitrate=28000 looksDefault=0"},
        {"assist 3x", 4, 2, true, true, false, 15000, true, "interp=1 backend=4 triple=1 bitrate=15000 looksDefault=1"},
        {"assist low latency", 5, 2, true, false, false, 23000, true, "interp=1 backend=5 triple=0 bitrate=23000 looksDefault=1"},
        {"unknown engine", 99, 2, true, false, false, 23000, true, "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1"},
        {"interpolation off", 0, 2, false, false, false, 28000, true, "interp=0 backend=4 triple=0 bitrate=28000 looksDefault=1"},
    };
    for (const Case& c : cases) {
        writeSettings(dir, {{"defaultver", 3}, {"width", 1920}, {"height", 1080}, {"fps", 120}, {"frameInterpolation", c.interp},
                            {"frucBackend", c.backend}, {"rendererSelection", c.renderer}, {"vkfrucEnableTriple", c.triple},
                            {"vkfrucPassiveMode", c.passive}, {"bitrate", c.bitrate}, {"autoadjustbitrate", c.autoAdjust},
                            {"frucQuality", 2}, {"vkfrucEnableNvOf", true}, {"vkfrucEdgeMvThreshold", 4.0}});
        expect(c.name, runSelf(dir, "show"), c.want, QString());
        // 沒存檔：下一次照樣搬一遍，結果相同
        expect(c.name, runSelf(dir, "save"), c.want, QString());
        {
            QSettings s;
            CHECK(s.value("defaultver").toInt() == 4);
            CHECK(!s.contains("frucQuality") && !s.contains("vkfrucEnableNvOf") && !s.contains("vkfrucPassiveMode") &&
                  !s.contains("vkfrucEdgeMvThreshold"));
            CHECK(s.value("frucBackend").toInt() == (c.backend == 5 ? 5 : 4));
        }
        // 存過之後是版本 4：原樣載入
        expect(c.name, runSelf(dir, "show"), c.want, QString());
    }

    // 全新安裝
    writeSettings(dir, {});
    expect("new install", runSelf(dir, "show"), "interp=0 backend=4 triple=0 bitrate=10000 looksDefault=1", QString());
    // 版本 4 的設定檔被手動改成不認得的值
    writeSettings(dir, {{"defaultver", 4}, {"frucBackend", 1}});
    expect("edited by hand", runSelf(dir, "show"), "interp=0 backend=4 triple=0 bitrate=10000 looksDefault=1", QString());
}

static void testCli(const QString& dir)
{
    writeSettings(dir, {{"defaultver", 4}, {"width", 1920}, {"height", 1080}, {"fps", 120}, {"frameInterpolation", false},
                        {"frucBackend", 5}, {"bitrate", 28000}});
    const QString off = "interp=0 backend=5 triple=0 bitrate=28000 looksDefault=1";
    const QString on = "interp=1 backend=5 triple=0 bitrate=23000 looksDefault=1";
    const QString backend4 = "interp=0 backend=4 triple=0 bitrate=28000 looksDefault=1";

    expect("no option", runSelf(dir, "cli"), off, QString());
    expect("--frame-interpolation", runSelf(dir, "cli", {"--frame-interpolation"}), on, QString());
    expect("--no-frame-interpolation", runSelf(dir, "cli", {"--no-frame-interpolation"}), off, QString());
    expect("--vk-triple", runSelf(dir, "cli", {"--frame-interpolation", "--vk-triple"}),
           "interp=1 backend=5 triple=1 bitrate=15000 looksDefault=1", QString());
    expect("--no-vk-triple", runSelf(dir, "cli", {"--no-vk-triple"}), off, QString());

    expect("server", runSelf(dir, "cli", {"--fruc-backend", "server"}), backend4, QString());
    expect("SERVER", runSelf(dir, "cli", {"--fruc-backend=SERVER"}), backend4, QString());
    expect("server-ll", runSelf(dir, "cli", {"--fruc-backend", "server-ll"}), off, QString());
    expect("Server-LL", runSelf(dir, "cli", {"--fruc-backend", "Server-LL"}), off, QString());
    for (const QString& v : {"generic", "nvidia", "ncnn", "rife", "directml", "Generic", "anything", ""}) {
        expect(qPrintable("--fruc-backend " + v), runSelf(dir, "cli", {"--fruc-backend=" + v}), backend4,
               QString("Warning: --fruc-backend %1 was removed; using frame interpolation").arg(v));
    }

    for (const QString& v : {"quality", "balanced", "performance", "ultra"}) {
        expect(qPrintable("--fruc-quality " + v), runSelf(dir, "cli", {"--fruc-quality", v}), off,
               "Warning: --fruc-quality no longer has any effect");
    }
    expect("--vk-nvof", runSelf(dir, "cli", {"--vk-nvof"}), off, "Warning: --vk-nvof no longer has any effect");
    expect("--no-vk-nvof", runSelf(dir, "cli", {"--no-vk-nvof"}), off, "Warning: --no-vk-nvof no longer has any effect");

    // 量測腳本常一起帶的組合
    expect("old benchmark line",
           runSelf(dir, "cli", {"--resolution", "1920x1080", "--fps", "120", "--renderer", "vulkan", "--frame-interpolation",
                                "--fruc-backend", "nvidia", "--fruc-quality", "performance", "--vk-nvof", "--no-vk-triple"}),
           "interp=1 backend=4 triple=0 bitrate=23000 looksDefault=1",
           "Warning: --fruc-backend nvidia was removed; using frame interpolation|"
           "Warning: --fruc-quality no longer has any effect|Warning: --vk-nvof no longer has any effect");

    // 打錯的參數照舊要報錯，確認上面不是「什麼都收」
    CHECK(runSelf(dir, "cli", {"--fruc-backendx", "server"}).exitCode == 1);
    CHECK(runSelf(dir, "cli", {"--renderer", "nothing"}).exitCode == 1);

    // 說明：拿掉的參數不列
    const Run help = runSelf(dir, "cli", {"--help"});
    CHECK(help.exitCode == 0 && help.stdoutText.contains("--frame-interpolation") && help.stdoutText.contains("server-ll"));
    CHECK(!help.stdoutText.contains("fruc-quality") && !help.stdoutText.contains("nvof") && !help.stdoutText.contains("FRUC"));
}

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName("VipleStreamTest");
    QCoreApplication::setApplicationName("PrefsCliTest");
    const QStringList args = app.arguments();
    if (args.size() >= 4 && args.at(1) == QLatin1String("--child")) {
        return runChild(args);
    }

    QTemporaryDir dir;
    if (!dir.isValid()) {
        printf("cannot create a temporary directory\n");
        return 2;
    }
    useSettingsIn(dir.path());
    testSettings(dir.path());
    testCli(dir.path());
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
