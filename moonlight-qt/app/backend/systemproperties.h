#pragma once

#include <QObject>
#include <QRect>

#include "SDL_compat.h"

class SystemProperties : public QObject
{
    Q_OBJECT

    friend class SystemPropertyQueryThread;

public:
    SystemProperties();
    ~SystemProperties();

    // Static properties queried synchronously during the constructor
    Q_PROPERTY(bool isRunningWayland MEMBER isRunningWayland CONSTANT)
    Q_PROPERTY(bool isRunningXWayland MEMBER isRunningXWayland CONSTANT)
    Q_PROPERTY(bool isWow64 MEMBER isWow64 CONSTANT)
    Q_PROPERTY(QString friendlyNativeArchName MEMBER friendlyNativeArchName CONSTANT)
    Q_PROPERTY(bool hasDesktopEnvironment MEMBER hasDesktopEnvironment CONSTANT)
    Q_PROPERTY(bool hasBrowser MEMBER hasBrowser CONSTANT)
    Q_PROPERTY(bool hasDiscordIntegration MEMBER hasDiscordIntegration CONSTANT)
    // §SETTINGS-ADV：有觸控螢幕才顯示「觸控螢幕當觸控板」（啟動時的快照）
    Q_PROPERTY(bool hasTouchscreen MEMBER hasTouchscreen CONSTANT)
    Q_PROPERTY(bool usesMaterial3Theme MEMBER usesMaterial3Theme CONSTANT)
    Q_PROPERTY(QString versionString MEMBER versionString CONSTANT)
    // §HID-PROBE：啟動探測發現的無回應 HID 裝置（人類可讀、同 VID:PID 去重，
    // 如 "Steam Controller Puck (28DE:1304)"；空字串 = 全部正常）。probe 在 main()
    // 早於本單例建立時已跑完，所以是 CONSTANT（啟動快照）；main.qml 在 runConfigChecks 區塊同步檢查。
    Q_PROPERTY(QString unresponsiveHidDevices MEMBER unresponsiveHidDevices CONSTANT)

    // Properties queried asynchronously (startAsyncLoad() must be called!)
    Q_PROPERTY(bool hasHardwareAcceleration MEMBER hasHardwareAcceleration NOTIFY hasHardwareAccelerationChanged)
    Q_PROPERTY(bool rendererAlwaysFullScreen MEMBER rendererAlwaysFullScreen NOTIFY rendererAlwaysFullScreenChanged)
    Q_PROPERTY(QString unmappedGamepads MEMBER unmappedGamepads NOTIFY unmappedGamepadsChanged)
    Q_PROPERTY(QSize maximumResolution MEMBER maximumResolution NOTIFY maximumResolutionChanged)
    Q_PROPERTY(bool supportsHdr MEMBER supportsHdr NOTIFY supportsHdrChanged)
    // §REVIEW-1104：暴露探測執行緒是否仍在執行，供 QML 判斷何時可安全呼叫 refreshDisplays()
    Q_PROPERTY(bool asyncLoadInProgress MEMBER asyncLoadInProgress NOTIFY asyncLoadInProgressChanged)

    // Either startAsyncLoad()+waitForAsyncLoad() or refreshDisplays() must be invoked first
    Q_INVOKABLE QRect getNativeResolution(int displayIndex);
    Q_INVOKABLE QRect getSafeAreaResolution(int displayIndex);
    Q_INVOKABLE int getRefreshRate(int displayIndex);
    // VipleStream: all unique refresh rates the display advertises at its
    // desktop resolution. Used by the FPS dropdown so we don't hide
    // 90/120/144 Hz modes just because the display is currently sitting
    // at 60 Hz. Returns empty list if displayIndex is out of bounds.
    Q_INVOKABLE QList<int> getSupportedRefreshRates(int displayIndex);

    Q_INVOKABLE void startAsyncLoad();
    // §PERF-1113 A21：頭盔 VR 介面啟動時用它取代 startAsyncLoad()：只查未對應的手把。不建測試視窗、不列舉顯示器、
    // 不探測解碼器（上面那組非同步屬性維持建構時的預設值；顯示器資料等有人要才查，見 ensureDisplaysQueried）
    Q_INVOKABLE void startLightLoad();
    Q_INVOKABLE void waitForAsyncLoad();
    Q_INVOKABLE void refreshDisplays();

    // §TIPS：轉場頁隨機挑一條操作說明（清單在 streaming/transitiontips.h）。headset＝這是頭盔上的轉場頁
    Q_INVOKABLE QString transitionTip(bool headset, bool gamepad) const;

signals:
    void unmappedGamepadsChanged();
    void hasHardwareAccelerationChanged();
    void rendererAlwaysFullScreenChanged();
    void maximumResolutionChanged();
    void supportsHdrChanged();
    // §REVIEW-1104：探測執行緒開始與結束（含拆窗與 SDL_QuitSubSystem 完成）時發信號
    void asyncLoadInProgressChanged();

private slots:
    void updateDecoderProperties(bool hasHardwareAcceleration, bool rendererAlwaysFullScreen, QSize maximumResolution, bool supportsHdr);

private:
    // §PERF-1113 A21：顯示器還沒列舉過就先列舉一次（四個顯示器 getter 的開頭呼叫）。startLightLoad() 的路徑沒有
    // startAsyncLoad() 裡那一次 refreshDisplays()，「getter 之前一定查過顯示器」的前提要靠這裡保住
    void ensureDisplaysQueried();

    QThread* systemPropertyQueryThread = nullptr;
    SDL_Window* testWindow = nullptr;
    bool unmappedGamepadsChecked = false;  // 未對應手把查過了（startLightLoad 或 startAsyncLoad）
    bool displaysQueried = false;          // refreshDisplays() 跑過了（不論有沒有成功）

    // Properties set by the constructor
    bool isRunningWayland;
    bool isRunningXWayland;
    bool isWow64;
    QString friendlyNativeArchName;
    bool hasDesktopEnvironment;
    bool hasBrowser;
    bool hasDiscordIntegration;
    bool hasTouchscreen;
    QString versionString;
    bool usesMaterial3Theme;
    QString unresponsiveHidDevices;   // §HID-PROBE

    // Properties only set if startAsyncLoad() is called
    bool hasHardwareAcceleration;
    bool rendererAlwaysFullScreen;
    QSize maximumResolution;
    bool supportsHdr;
    QString unmappedGamepads;
    // §REVIEW-1104：只在探測執行緒執行期間為 true
    bool asyncLoadInProgress = false;

    // Properties set by refreshDisplays()
    QList<QRect> monitorNativeResolutions;
    QList<QRect> monitorSafeAreaResolutions;
    QList<int> monitorRefreshRates;
    // VipleStream: per-display list of all unique refresh rates advertised
    // at the desktop resolution. Indexed by displayIndex.
    QList<QList<int>> monitorSupportedRefreshRates;
};

