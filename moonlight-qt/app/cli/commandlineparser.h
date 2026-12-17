#pragma once

#include "settings/streamingpreferences.h"
#include "cli/decodebench.h"
#include "cli/v4l2probe.h"
#include "cli/xrprobe.h"

#include <QMap>
#include <QString>

class GlobalCommandLineParser
{
public:
    enum ParseResult {
        NormalStartRequested,
        StreamRequested,
        QuitRequested,
        PairRequested,
        ListRequested,
        // VipleStream §FRUC-VALIDATE — 離線 FRUC 品質量測模式（dev-only）。
        FrucOfflineRequested,
        // VipleStream — 頭盔提示框圖片離線預覽（dev-only）。
        XrToastPreviewRequested,
        // VipleStream — 頭盔「串流狀態」面板離線預覽（dev-only）。
        XrStatusPreviewRequested,
        // VipleStream 2.0 §SF-PROBE（M2a）— Steam Frame 探測動作。main.cpp 在
        // QGuiApplication 之前就以 QCoreApplication 派發（見 earlyProbeAction），
        // 一般（QGuiApplication）路徑不會看到這三個值。
        XrProbeRequested,
        V4l2ProbeRequested,
        DecodeBenchRequested,
        // VipleStream 2.0 §VR-PLAYER — 頭盔影片模式（VrLauncher 開的子行程，也可以直接從命令列跑）
        PlayRequested,
    };

    GlobalCommandLineParser();
    virtual ~GlobalCommandLineParser();

    ParseResult parse(const QStringList &args);

    // §SF-PROBE（M2a R1）：main() 最前面（還沒有任何 Qt application 物件）用的 argv
    // 掃描。規則與 parse() 相同：第一個不是選項、而且是已知動作名稱的字決定動作。
    // 決定的動作是三個探測動作之一時回傳其正規名稱（"xr-probe"、"v4l2-probe"、
    // "decode-bench"，指向靜態字串），否則回傳 nullptr。只用 C 字串比較，不碰 Qt 物件。
    static const char* earlyProbeAction(int argc, char* argv[]);

    // §VR-PREFLIGHT（dev）：--vr-test-preflight 的腳本（格式見 backend/vrpreflight.h 的 TestScript，parse() 已經
    // 檢查過）；沒帶＝空字串。只有一般啟動（GUI，沒有動作名稱）認得這個旗標——往返時間檢查只在 GUI 的 VR 啟動器裡，
    // 帶在其他動作上會照「不認得的選項」報錯。值不進 StreamingPreferences，不會被存起來。
    QString vrTestPreflight() const { return m_VrTestPreflight; }
    // §VR-PLAYER（dev）：--dev-video "<分頁>[,url=<網址>][,grab=<秒>:<png>][,play=<秒>][,host=<主機名>][,dir=<子資料夾>]"——
    // 一般啟動時直接開影片模式的某個分頁、瀏覽器開這個網址、幾秒後把畫面存成 PNG、幾秒後按「Play in VR」、PC 分頁上線後
    // 自動點進這台主機（帶 dir＝再進第一個分享資料夾裡的這個子資料夾，「.」＝分享資料夾本身）（無人驗測用）。沒帶＝空字串
    QString devVideo() const { return m_DevVideo; }
    // §F9：--dev-update-url。只存在這次行程（parse() 寫進函式內的 static），不進設定、不讀環境變數。
    // main.cpp 不必改，Updater 與 AutoUpdateChecker 直接讀。
    static QString devUpdateUrl();
    static bool isAllowedDevUpdateUrl(const QString& url);
    // §VIPLE-REPORT（dev）：本機假收件端網址（僅允許 http://127.0.0.1 或 http://localhost）與攔截輸出檔路徑
    static QString devLogdropUrl();
    static QString devReportDumpPath();
    // §VR-NETBENCH（dev）：--dev-netbench——一般啟動後主機一上線就自動開始設定頁的「測試網路」（無人驗測用）
    bool devNetBench() const { return m_DevNetBench; }
    // §VR-SHELL（dev）：--vr-shell "<xr|noxr|off>[,dump=<秒>:<png>][,test=<腳本>]"——頭盔 VR 介面（Frame 上預設就是 xr；
    // 格式見 backend/xrshell.h，parse() 已經檢查過）。沒帶＝空字串
    QString vrShell() const { return m_VrShell; }

private:
    QString m_VrTestPreflight;
    QString m_DevVideo;
    bool m_DevNetBench = false;
    QString m_VrShell;
};

class QuitCommandLineParser
{
public:
    QuitCommandLineParser();
    virtual ~QuitCommandLineParser();

    void parse(const QStringList &args);

    QString getHost() const;

private:
    QString m_Host;
};

class PairCommandLineParser
{
public:
    PairCommandLineParser();
    virtual ~PairCommandLineParser();

    void parse(const QStringList &args);

    QString getHost() const;
    QString getPredefinedPin() const;

private:
    QString m_Host;
    QString m_PredefinedPin;
};

class StreamCommandLineParser
{
public:
    StreamCommandLineParser();
    virtual ~StreamCommandLineParser();

    void parse(const QStringList &args, StreamingPreferences *preferences);

    QString getHost() const;
    QString getAppName() const;
    bool isTakeover() const;
    bool isXrHandBack() const { return m_XrHandBack; }
    bool isVrHostAction() const { return m_VrHostAction; }

private:
    QString m_Host;
    QString m_AppName;
    bool m_Takeover = false;
    bool m_XrHandBack = false;  // §VR-SHELL：--xr-handback（頭盔 VR 介面開的子行程）
    bool m_VrHostAction = false;  // §VR-HOST-ACTION：--vr-host-action
    QMap<QString, StreamingPreferences::WindowMode> m_WindowModeMap;
    QMap<QString, StreamingPreferences::AudioConfig> m_AudioConfigMap;
    QMap<QString, StreamingPreferences::VideoCodecConfig> m_VideoCodecMap;
    QMap<QString, StreamingPreferences::VideoDecoderSelection> m_VideoDecoderMap;
    QMap<QString, StreamingPreferences::CaptureSysKeysMode> m_CaptureSysKeysModeMap;
    QMap<QString, StreamingPreferences::FrucBackend> m_FrucBackendMap;
    QMap<QString, StreamingPreferences::FrucQuality> m_FrucQualityMap;
    QMap<QString, StreamingPreferences::RendererSelection> m_RendererSelectionMap;
    // VipleStream §K — MP-QUIC scheduler selector. mpQuicScheduler is plain int
    // (0=auto, 1=min-rtt, 2=aggregate, 3=redundant, 4=ecf — see QuicTransport.h).
    QMap<QString, int> m_QuicSchedulerMap;
};

// VipleStream 2.0 §VR-PLAYER：viplestream play <檔案或網址> [選項]。選項不寫回偏好設定。
class PlayCommandLineParser
{
public:
    void parse(const QStringList &args);

    QString source;
    QString audioSource;
    QString title;
    QString format = QStringLiteral("auto");
    double startSec = 0.0;
    float volume = 1.0f;
    int screenPreset = 1;
    bool hwDecode = true;
    int durationSec = 0;
    bool noXr = false;
    QString testScript;
    QString dumpPanelPath;
    QString dumpFramePath;
    bool testPointer = false;
    QString userAgent;
    QString httpHeaders;
    QString xrRuntimeJson;
    int traceFrames = 0;
    bool xrHandBack = false;  // §VR-SHELL：--xr-handback（頭盔 VR 介面開的子行程）
};

class ListCommandLineParser
{
public:
    ListCommandLineParser();
    virtual ~ListCommandLineParser();

    void parse(const QStringList &args);

    QString getHost() const;
    bool isPrintCSV() const;
    bool isVerbose() const;

private:
    QString m_Host;
    bool m_PrintCSV;
    bool m_Verbose;
};

// VipleStream §FRUC-VALIDATE — 離線 FRUC 品質量測（dev-only）。
// 用法：viplestream fruc-offline <input_dir> <dump_dir> <width> <height>
// 把 input_dir 的 PNG 序列當輸入幀，餵真實 VkFrucRenderer（SW + FRUC + dump），
// dump 出 real/interp 幀到 dump_dir，供 fruc_metrics.py 對 GT 比對。
class FrucOfflineCommandLineParser
{
public:
    FrucOfflineCommandLineParser();
    virtual ~FrucOfflineCommandLineParser();

    void parse(const QStringList &args);

    QString getInputDir() const;
    QString getDumpDir() const;
    int getWidth() const;
    int getHeight() const;

private:
    QString m_InputDir;
    QString m_DumpDir;
    int m_Width = 0;
    int m_Height = 0;
};

// 開發用（dev-only）：把頭盔提示圖算繪成 1280x160 PNG，檢查自動縮字與換行結果。
// 用法：viplestream xr-toast-preview <out.png> <text>
class XrToastPreviewCommandLineParser
{
public:
    void parse(const QStringList &args);

    QString outPath() const { return m_OutPath; }
    QString text() const { return m_Text; }

private:
    QString m_OutPath;
    QString m_Text;
};

// 開發用（dev-only）：把頭盔「串流狀態」面板（§VR-HUD）的各種狀態 × 每一個語系畫成 PNG，並回報有沒有放不下的。
// 用法：viplestream xr-status-preview <輸出目錄>。結束碼：0 全部放得下、1 有放不下的、2 讀檔或存檔失敗
class XrStatusPreviewCommandLineParser
{
public:
    void parse(const QStringList &args);

    QString outDir() const { return m_OutDir; }

private:
    QString m_OutDir;
};

// VipleStream 2.0 §SF-PROBE（M2a）— Steam Frame 探測動作的命令列（dev）。
// 只負責把命令列轉成各 probe 的選項結構（定義在 cli/<probe>.h），實際探測在 run*()。
// 命令列錯誤走 CommandLineParser::showError（結束碼 1 = ProbeUtil::kExitCliError）；
// --help／--version 走 fastExit（_exit），與其他動作相同。
//
// 用法：viplestream xr-probe [--session] [--xr-runtime-json <path>] [--loader-debug] [--json <path>]
class XrProbeCommandLineParser
{
public:
    void parse(const QStringList &args);
    const XrProbeOptions& options() const;

private:
    XrProbeOptions m_Options;
};

// 用法：viplestream v4l2-probe [--device </dev/videoN>] [--header-test h264|hevc|all [--expbuf]] [--json <path>]
class V4l2ProbeCommandLineParser
{
public:
    void parse(const QStringList &args);
    const V4l2ProbeOptions& options() const;

private:
    V4l2ProbeOptions m_Options;
};

// 用法：viplestream decode-bench <file> [--codec …] [--decoder …] [--out …] [--fps N] …（見 --help）
class DecodeBenchCommandLineParser
{
public:
    void parse(const QStringList &args);
    const DecodeBenchOptions& options() const;

private:
    DecodeBenchOptions m_Options;
};
