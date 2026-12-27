import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3
import QtQuick.Window 2.2
import QtQuick.Controls.Material 2.2

import ComputerManager 1.0
import AutoUpdateChecker 1.0
import Updater 1.0
import StreamingPreferences 1.0
import SystemProperties 1.0
import SdlGamepadKeyNavigation 1.0
import VrLauncher 1.0
import VrNetBench 1.0
import LogDrop 1.0
import HostActionFlow 1.0

// §VR-SHELL（2026-10-20）：主畫面的內容（工具列、StackView、對話框）。外殼有兩種：平面視窗 main.qml（ApplicationWindow）
// 與頭盔 VR 介面 VrShell.qml（離屏畫進 XR 面板，backend/xrshell.cpp）。兩個外殼的根物件都叫 window，都提供 theme、
// pollingActive、clearOnBack；其他頁面照舊用 window.theme 等存取。視窗的顯示／隱藏與主機輪詢由外殼處理。
Page {
    id: appContent

    // This function runs prior to creation of the initial StackView item
    function doEarlyInit() {
        // Override the background color (was a neutral #303030 gray
        // for Material 3 contrast against GFE's placeholder box art;
        // the VS palette already has enough contrast so we use ink2,
        // a slightly raised warm-black surface, instead).
        if (SystemProperties.usesMaterial3Theme) {
            window.Material.background = window.theme.ink2
        }

        SdlGamepadKeyNavigation.enable()
    }

    Component.onCompleted: {
        // §VR-UNIFY：頭盔不再選模式。CLI（runConfigChecks=false）不改清單的抓法。
        if (VrLauncher.devVideoTab >= 0) {
            // §VR-PLAYER（dev，--dev-video）：直接開影片模式
            console.warn("[VIPLE-PLAYER] dev video: opening the video page")
            Qt.callLater(function() { navigateTo("qrc:/gui/VideoView.qml", VideoView) })
        }
        // §VR-UNIFY：頭盔不再跳模式對話框。清單一律用 vr=1 抓，SteamVR Home 與 <VrKind> 才看得到。
        // blockedReason 不空時清單仍是融合的：純 VR 點下去會顯示原因，可選的改開虛擬螢幕。
        if (runConfigChecks && VrLauncher.available) {
            ComputerManager.setVrAppLists(true)
        }

        // Display any modal dialogs for configuration warnings
        if (runConfigChecks) {
            if (SystemProperties.isWow64) {
                wow64Dialog.open()
            }

            // §HID-PROBE：啟動探測發現無回應的 HID 裝置（例：Steam Controller Puck 卡死，
            // 見 backend/hidprobe.cpp）。probe 在 main() 已跑完、屬性是 CONSTANT，同步檢查即可。
            // CLI stream 路徑 runConfigChecks=false 不會進來——那邊靠 Session 的 launch warning + log。
            if (SystemProperties.unresponsiveHidDevices) {
                unresponsiveHidDialog.devices = SystemProperties.unresponsiveHidDevices
                unresponsiveHidDialog.open()
            }

            // §PERF-1113 A31：先把手把導覽開起來（doEarlyInit 也會呼叫，有防重入），下面的未對應手把檢查就沿用
            // 已經開好的手把子系統與載好的對應表；順序反過來的話，檢查做完會把子系統整個關掉（對應表一起清掉），
            // 導覽再從頭初始化、再解析一次對應表
            SdlGamepadKeyNavigation.enable()

            // Hardware acceleration and unmapped gamepads are checked asynchronously
            SystemProperties.hasHardwareAccelerationChanged.connect(hasHardwareAccelerationChanged)
            SystemProperties.unmappedGamepadsChanged.connect(hasUnmappedGamepadsChanged)
            if (window.vrShell === true) {
                // §PERF-1113 A21：頭盔 VR 介面只查未對應的手把。解碼器探測與顯示器列舉在這裡用不到
                // （VR 串流在子行程自己探測，頭盔上的探測結果也等於預設值），省下主執行緒建測試視窗與背景那次探測。
                // 用外殼自己的 vrShell 屬性判斷：VrLauncher.shellActive 在這個時間點還是 false
                SystemProperties.startLightLoad()
            }
            else {
                SystemProperties.startAsyncLoad()
            }
        }

        // §LOGDROP：同意是空的才問一次；命令列串流不檢查設定。
        // 2026-11-28：頭盔的 VR 介面原本被排除（window.vrShell），結果頭盔使用者從來沒被問過、同意一直是空的、
        // 永遠不會自動上傳——外部 VR 使用者只有 server 的報告、沒有頭盔的。對話框在面板裡可以用雷射與手把操作
        // （和原本的模式對話框同一種 NavigableDialog）。無人驗測的頭盔已經有同意值，不會被擋。
        if (runConfigChecks && LogDrop.consent === "") {
            logDropConsentDialog.open()
        }
    }

    function hasHardwareAccelerationChanged() {
        if (!SystemProperties.hasHardwareAcceleration && StreamingPreferences.videoDecoderSelection !== StreamingPreferences.VDS_FORCE_SOFTWARE) {
            if (SystemProperties.isRunningXWayland) {
                xWaylandDialog.open()
            }
            else {
                noHwDecoderDialog.open()
            }
        }
    }

    function hasUnmappedGamepadsChanged() {
        if (SystemProperties.unmappedGamepads) {
            unmappedGamepadDialog.unmappedGamepads = SystemProperties.unmappedGamepads
            unmappedGamepadDialog.open()
        }
    }

    // It would be better to use TextMetrics here, but it always lays out
    // the text slightly more compactly than real Text does in ToolTip,
    // causing unexpected line breaks to be inserted
    Text {
        id: tooltipTextLayoutHelper
        visible: false
        font: ToolTip.toolTip.font
        text: ToolTip.toolTip.text

        // This configures the maximum width of the singleton attached QML ToolTip. If left unconstrained,
        // it will never insert a line break and just extend on forever.
        // （附加屬性必須掛在 Item 派生元素上；掛根 ApplicationWindow 會產生 QML 警告）
        ToolTip.toolTip.contentWidth: Math.min(tooltipTextLayoutHelper.width, 400)
    }

    function goBack() {
        // §REVIEW-1104：Steam 帳號切換的輪詢還在 GUI 執行緒時，返回會把 AppView 拆掉
        if (stackView.steamSwitchInProgress) {
            return
        }
        if (window.clearOnBack) {
            // Pop all items except the first one
            stackView.pop(null)
            window.clearOnBack = false
        }
        else {
            stackView.pop()
        }
    }

    StackView {
        id: stackView
        // §REVIEW-1104：AppView 切換 Steam 帳號時設這旗標，goBack 才擋得住返回（屬性放這一層，其他頁沒有這個欄位）
        property bool steamSwitchInProgress : false
        // §HOST-OUTDATED：進入較舊主機時的提示（PcView.remindIfOutdated）。它跨頁留著，下一頁自己的提示要排在它下面
        property var hostReminder: null
        anchors.fill: parent
        focus: true

        Component.onCompleted: {
            // Perform our early initialization before constructing
            // the initial view and pushing it to the StackView
            doEarlyInit()
            push(initialView)
        }

        onCurrentItemChanged: {
            // Ensure focus travels to the next view when going back
            if (currentItem) {
                currentItem.forceActiveFocus()
            }
        }

        Keys.onEscapePressed: {
            if (depth > 1) {
                goBack()
            }
            else {
                quitConfirmationDialog.open()
            }
        }

        Keys.onBackPressed: {
            if (depth > 1) {
                goBack()
            }
            else {
                quitConfirmationDialog.open()
            }
        }

        Keys.onMenuPressed: {
            settingsButton.clicked()
        }

        // This is a keypress we've reserved for letting the
        // SdlGamepadKeyNavigation object tell us to show settings
        // when Menu is consumed by a focused control.
        Keys.onHangupPressed: {
            settingsButton.clicked()
        }
    }

    function navigateTo(url, objectType)
    {
        var existingItem = stackView.find(function(item, index) {
            return item instanceof objectType
        })

        if (existingItem !== null) {
            // Pop to the existing item
            stackView.pop(existingItem)
        }
        else {
            // Create a new item
            stackView.push(url)
        }
    }

    // §VR-UNIFY：AppView 的 Video 磚經由 stackView.parent 呼叫。返回時 StackView 彈回原來的那一頁（清單或主機清單）
    function openVideoPage() {
        navigateTo("qrc:/gui/VideoView.qml", VideoView)
    }

    header: ToolBar {
        id: toolBar

        // Single source of truth for the Safe/Bold split inside this
        // ToolBar — readable by child Labels / icons / the version row.
        readonly property bool bold: StreamingPreferences.designVariant == StreamingPreferences.DV_BOLD

        // Bold: lime banner with dark ink text/icons (matches the
        // Claude Design mock — the masthead is the one block of the
        // UI that inverts from the dark-on-lime-accent norm to
        // dark-on-lime-field). Safe: the original dark ink ToolBar
        // with lime accents.
        background: Rectangle {
            color: toolBar.bold ? window.theme.lime : window.theme.ink
        }
        // Material.foreground drives the default text colour and —
        // because QtQuick.Controls 2 tints AbstractButton icons with
        // it by default — the ToolButton SVG icons inside the row
        // layout below. Flipping it to limeInk gives us dark icons
        // on the lime banner for free, no ColorOverlay needed.
        Material.foreground: toolBar.bold ? window.theme.limeInk : window.theme.paper

        // Bold variant uses a taller masthead to fit the bigger display
        // title; Safe variant keeps the original 60dp row height.
        height: toolBar.bold ? 80 : 60
        anchors.topMargin: 5
        anchors.bottomMargin: 5

        // VipleStream editorial masthead — magazine-cover-style title
        // block centred in the toolbar. Bold variant renders a two-line
        // block (lime-ink mono meta + giant display title) over the
        // lime field. Safe variant renders a single-line title with a
        // smaller lime meta prefix over ink.
        Column {
            id: titleLabel
            visible: toolBar.width > 700
            anchors.centerIn: parent
            spacing: 1

            // Map the stackView top to a §NN / meta string. Undefined
            // currentItem during transitions gets a safe placeholder.
            property var _ci: stackView.currentItem
            property string sectionMeta: {
                if (!_ci) return "VIPLESTREAM"
                if (_ci instanceof PcView)       return "§ 01 · " + qsTr("HOSTS")
                if (_ci instanceof AppView)      return "§ 03 · " + qsTr("LIBRARY") + " · " + (_ci.objectName || "")
                if (_ci instanceof SettingsView) return "§ 04 · " + qsTr("SETTINGS")
                // Segue pages + misc — fall back to a generic lead-in.
                return "VIPLESTREAM · " + (_ci.objectName || "")
            }
            property string displayTitle: {
                if (!_ci) return "VipleStream"
                if (_ci instanceof PcView)       return qsTr("Hosts")
                if (_ci instanceof AppView)      return _ci.objectName || qsTr("Library")
                if (_ci instanceof SettingsView) return qsTr("Settings")
                return _ci.objectName || "VipleStream"
            }

            Label {
                textFormat: Text.PlainText  // §REVIEW-1119：sectionMeta 也串了網路來的主機名稱，不當成 HTML
                text: titleLabel.sectionMeta
                anchors.horizontalCenter: parent.horizontalCenter
                font.pointSize: 9
                font.family: "IBM Plex Mono"
                font.letterSpacing: 1.6
                font.capitalization: Font.AllUppercase
                // Bold: dark ink over lime field. Safe: lime over ink.
                color: toolBar.bold ? window.theme.limeInk : window.theme.lime
            }
            Label {
                textFormat: Text.PlainText  // §REVIEW-1111（第二輪）：主機名稱來自網路，不當成 HTML 解讀
                text: titleLabel.displayTitle
                anchors.horizontalCenter: parent.horizontalCenter
                // Bold: large display-type cover title.
                // Safe: quieter single-line title that fits the 60dp strip.
                font.pointSize: toolBar.bold ? 24 : 17
                font.family: "Space Grotesk"
                font.bold: true
                font.letterSpacing: toolBar.bold ? -1.0 : -0.3
                color: toolBar.bold ? window.theme.ink : window.theme.paper
                elide: Label.ElideRight
            }
        }

        RowLayout {
            spacing: 10
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.fill: parent

            NavigableToolButton {
                // Only make the button visible if the user has navigated somewhere.
                visible: stackView.depth > 1

                iconSource: "qrc:/res/arrow_left.svg"

                onClicked: goBack()

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            // Narrow-window fallback: when the toolbar is <700px wide the
            // full Bold masthead hides (toolBar.width gate above) and
            // this single-line label takes over so the title isn't lost.
            Label {
                id: titleRowLabel
                font.pointSize: 16
                font.family: "Space Grotesk"
                font.bold: true
                elide: Label.ElideRight
                // Inverts with the banner: ink on lime (Bold) / paper on ink (Safe).
                color: toolBar.bold ? window.theme.ink : window.theme.paper
                horizontalAlignment: Qt.AlignHCenter
                verticalAlignment: Qt.AlignVCenter
                Layout.fillWidth: true

                // We need this label to always be visible so it can occupy
                // the remaining space in the RowLayout. To "hide" it, we
                // just set the text to empty string.
                textFormat: Text.PlainText  // §REVIEW-1111（第二輪）
                text: !titleLabel.visible && stackView.currentItem ? stackView.currentItem.objectName : ""
            }

            // Editorial version meta: live-dot + monospace label.
            // Bold banner is lime so the dot flips to ink and text to
            // limeInk for contrast; Safe keeps the original lime-dot
            // over dark ink.
            Row {
                id: versionLabel
                visible: stackView.currentItem instanceof SettingsView
                spacing: 6

                Rectangle {
                    width: 7
                    height: 7
                    radius: 1   // sharp edges to match editorial vibe
                    color: toolBar.bold ? window.theme.ink : window.theme.lime
                    anchors.verticalCenter: parent.verticalCenter
                }
                Label {
                    text: "VIPLESTREAM · v" + SystemProperties.versionString
                    font.pointSize: 10
                    font.family: "IBM Plex Mono"  // qrc-embedded, registered in main.cpp
                    font.letterSpacing: 1.2
                    font.capitalization: Font.AllUppercase
                    color: toolBar.bold ? window.theme.limeInk : window.theme.paper
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            // VipleStream rebrand: upstream had a toolbar button here
            // linking to moonlight-stream.org/discord (the Moonlight
            // community server). VipleStream doesn't run that community
            // and we don't want to dump our users into someone else's
            // support channel by accident, so the button is removed.
            // If a VipleStream-specific Discord/Matrix/etc. server is
            // added later, restore a NavigableToolButton here that
            // points at it.

            NavigableToolButton {
                id: addPcButton
                visible: stackView.currentItem instanceof PcView

                iconSource:  "qrc:/res/ic_add_to_queue_white_48px.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Add PC manually") + (newPcShortcut.nativeText ? (" ("+newPcShortcut.nativeText+")") : "")

                Shortcut {
                    id: newPcShortcut
                    // StandardKey 可能有多組鍵位；用 sequences 全綁，避免 QML 警告
                    sequences: [StandardKey.New]
                    onActivated: addPcButton.clicked()
                }

                onClicked: {
                    addPcDialog.open()
                }

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            // §VR-UNIFY：影片不一定要有 host，所以入口在主機清單（原本模式切換鈕的位置）。
            // app 清單裡的 Video 磚是另一個入口。這個建置沒有播放器（playerAvailable 為假）時兩處都不出現
            NavigableToolButton {
                id: videoButton
                visible: VrLauncher.playerAvailable && !VrLauncher.running && stackView.currentItem instanceof PcView

                iconSource: "qrc:/res/ic_movie_white_48px.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered || visualFocus
                ToolTip.text: qsTr("Video")

                onClicked: {
                    openVideoPage()
                }

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                property string browserUrl: ""
                property string newVersion: ""

                id: updateButton

                iconSource: "qrc:/res/update.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                // §REVIEW-1104：visible 是按鈕自己的可見性，更新鈕一出現提示就會自己打開
                ToolTip.visible: hovered || visualFocus

                // Invisible until we get a callback notifying us that
                // an update is available
                visible: false

                // VipleStream Phase B — 點擊不再只是開 browser，改成觸發
                // updateDialog 跑 download → swap-via-helper → relaunch 的
                // 完整流程。Updater backend 處理檔案鎖 / UAC / AppImage
                // mv-and-restart 三條 platform-specific path。
                onClicked: {
                    updateDialog.openForVersion(newVersion, browserUrl)
                }

                function updateAvailable(version, url)
                {
                    ToolTip.text = qsTr("Update available for VipleStream: Version %1").arg(version)
                    updateButton.newVersion = version
                    updateButton.browserUrl = url
                    updateButton.visible = true
                    // §AUTO-UPDATE：設定成自動安裝、本平台能自己裝、一般介面啟動（不是命令列串流／結束），而且還停在電腦清單、
                    // 程式清單或設定頁（串流畫面在第 3 層以上）時直接下載安裝；其他情況維持右上角的更新按鈕
                    // Quest（Android）：backgroundInstallSupported 為 false，一定要使用者按下更新才下載。
                    if (StreamingPreferences.updateMode === 2 && Updater.backgroundInstallSupported &&
                            initialView === "qrc:/gui/PcView.qml" && stackView.depth <= 2) {
                        updateDialog.startAutomatic(version, url)
                    }
                }

                Component.onCompleted: {
                    // VipleStream Phase A — re-wired to GitHub Releases API of
                    // finaltwinsen/VipleStream (the upstream moonlight-stream.org
                    // endpoint is not applicable to the fork; see backend/
                    // autoupdatechecker.cpp).
                    // §PERF-1113 A6：命令列的串流／結束（runConfigChecks=false）不檢查更新：這顆按鈕在那裡沒有人看得到，
                    // 每個串流子行程卻都對外發一次查詢
                    if (!runConfigChecks) {
                        return
                    }
                    AutoUpdateChecker.onUpdateAvailable.connect(updateAvailable)
                    // §AUTO-UPDATE：0＝不自動檢查（設定頁可改）
                    if (StreamingPreferences.updateMode !== 0) {
                        AutoUpdateChecker.start()
                    }
                }

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                id: helpButton
                // §SHORTCUTS（2026-11-13）：這顆鍵改成打開快捷鍵列表（原本只開線上說明，頭盔上沒有瀏覽器就整顆不見）

                iconSource: "qrc:/res/question_mark.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Help") + (helpShortcut.nativeText ? (" ("+helpShortcut.nativeText+")") : "")

                Shortcut {
                    id: helpShortcut
                    // 同上：sequences 全綁多組 StandardKey 鍵位
                    sequences: [StandardKey.HelpContents]
                    onActivated: helpButton.clicked()
                }

                // TODO need to make sure browser is brought to foreground.
                // VipleStream rebrand: 與 Android 端 HelpLauncher.launchSetupGuide
                // 對齊，導向 fork 的 README；upstream moonlight-docs/wiki 已不適用。
                onClicked: shortcutsDialog.open()

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                id: reportButton

                iconSource: "qrc:/res/bug_report.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered || visualFocus
                ToolTip.text: qsTr("Report a problem")

                onClicked: reportProblemDialog.openDialog()

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                // TODO: Implement gamepad mapping then unhide this button
                visible: false

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Gamepad Mapper")

                iconSource: "qrc:/res/ic_videogame_asset_white_48px.svg"

                onClicked: navigateTo("qrc:/gui/GamepadMapper.qml", GamepadMapper)

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                id: settingsButton

                iconSource:  "qrc:/res/settings.svg"

                onClicked: navigateTo("qrc:/gui/SettingsView.qml", SettingsView)

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }

                Shortcut {
                    id: settingsShortcut
                    sequence: StandardKey.Preferences
                    onActivated: settingsButton.clicked()
                }

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Settings") + (settingsShortcut.nativeText ? (" ("+settingsShortcut.nativeText+")") : "")
            }
        }
    }

    ErrorMessageDialog {
        id: noHwDecoderDialog
        text: qsTr("No functioning hardware accelerated video decoder was detected by VipleStream. " +
                   "Your streaming performance may be severely degraded in this configuration.")
        helpText: qsTr("Click the Help button for more information on solving this problem.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Fixing-Hardware-Decoding-Problems"
    }

    ErrorMessageDialog {
        id: xWaylandDialog
        text: qsTr("Hardware acceleration doesn't work on XWayland. Continuing on XWayland may result in poor streaming performance. " +
                   "Try running with QT_QPA_PLATFORM=wayland or switch to X11.")
        helpText: qsTr("Click the Help button for more information.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Fixing-Hardware-Decoding-Problems"
    }

    NavigableMessageDialog {
        id: wow64Dialog
        standardButtons: Dialog.Ok | Dialog.Cancel
        text: qsTr("This version of VipleStream isn't optimized for your PC. Please download the '%1' version of VipleStream for the best streaming performance.").arg(SystemProperties.friendlyNativeArchName)
        onAccepted: {
            // §REVIEW-1104：對話框要使用者下載對應架構的 VipleStream，卻開了上游 Moonlight 的發布頁
            Qt.openUrlExternally("https://github.com/finaltwinsen/VipleStream/releases");
        }
    }

    UpdateDialog {
        id: updateDialog
    }

    ReportProblemDialog {
        id: reportProblemDialog
    }

    ErrorMessageDialog {
        id: unmappedGamepadDialog
        property string unmappedGamepads : ""
        text: qsTr("VipleStream detected gamepads without a mapping:") + "\n" + unmappedGamepads
        helpTextSeparator: "\n\n"
        helpText: qsTr("Click the Help button for information on how to map your gamepads.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Gamepad-Mapping"
    }

    // §HID-PROBE：HID 裝置無回應警告。用 NavigableMessageDialog 而非 ErrorMessageDialog：
    // 後者的 Help 鈕預設連到 moonlight troubleshooting wiki，與此無關。
    NavigableMessageDialog {
        id: unresponsiveHidDialog
        property string devices : ""
        standardButtons: Dialog.Ok
        text: qsTr("VipleStream found a HID device that is not responding:") + "\n" + devices + "\n\n" +
              qsTr("Gamepad detection and Steam Controller passthrough are disabled until it responds again. Unplug and replug the device; if VipleStream still does not see it, restart VipleStream.")
    }

    // This dialog appears when quitting via keyboard or gamepad button
    NavigableMessageDialog {
        id: quitConfirmationDialog
        standardButtons: Dialog.Yes | Dialog.No
        text: qsTr("Are you sure you want to quit?")
        // For keyboard/gamepad navigation
        onAccepted: Qt.quit()
    }

    // HACK: This belongs in StreamSegue but keeping a dialog around after the parent
    // dies can trigger bugs in Qt 5.12 that cause the app to crash. For now, we will
    // host this dialog in a QML component that is never destroyed.
    //
    // To repro: Start a stream, cut the network connection to trigger the "Connection
    // terminated" dialog, wait until the app grid times out back to the PC grid, then
    // try to dismiss the dialog.
    ErrorMessageDialog {
        id: streamSegueErrorDialog

        property bool quitAfter: false

        onClosed: {
            if (quitAfter) {
                Qt.quit()
            }

            // StreamSegue assumes its dialog will be re-created each time we
            // start streaming, so fake it by wiping out the text each time.
            text = ""
        }
    }

    // §SHORTCUTS：串流中的快捷鍵列表。頭盔（VrLauncher.available）列控制器的操作，其他裝置列鍵盤與手把的。
    // 2D 串流與 VR 串流的操作盡量一樣；只有一邊有的那幾項分開列。
    NavigableDialog {
        id: shortcutsDialog
        standardButtons: SystemProperties.hasBrowser ? (Dialog.Ok | Dialog.Help) : Dialog.Ok
        onHelpRequested: Qt.openUrlExternally("https://github.com/finaltwinsen/VipleStream#readme")

        function row(keys, what) {
            return "<tr><td style='padding-right:18px'><b>" + keys + "</b></td><td>" + what + "</td></tr>"
        }
        function section(title) {
            return "<tr><td colspan='2' style='padding-top:10px'><u>" + title + "</u></td></tr>"
        }
        function build() {
            var t = "<table>"
            if (VrLauncher.available) {
                t += section(qsTr("VR controllers - flat-screen and VR streams"))
                t += row(qsTr("A + X + trigger + grip"), qsTr("End the stream"))
                t += row(qsTr("Both menu buttons, 2 seconds"), qsTr("Switch Xbox controller mode"))
                t += row(qsTr("Both thumbsticks pressed, 1.5 seconds"), qsTr("Switch steering wheel mode (in Xbox controller mode)"))
                t += section(qsTr("VR controllers - flat-screen stream only"))
                t += row(qsTr("Trigger / grip"), qsTr("Left click / right click"))
                t += row(qsTr("Thumbstick up / down"), qsTr("Scroll"))
                t += row(qsTr("Left menu button"), qsTr("Open or close the virtual keyboard"))
                t += row(qsTr("Left menu button, 1 second"), qsTr("Bring the screen back in front of you"))
                t += section(qsTr("VR controllers - VR stream only"))
                t += row(qsTr("Menu + trigger on one hand, 1 second"), qsTr("Open the SteamVR dashboard on the PC"))
                t += row(qsTr("Menu + grip on one hand, 1 second"), qsTr("Open or close the virtual keyboard"))
                t += row(qsTr("Trigger on the white bar under the keyboard"), qsTr("Drag the virtual keyboard"))
                t += section(qsTr("Xbox controller mode"))
                t += row(qsTr("Right A / B / X / Y"), qsTr("A / B / X / Y"))
                t += row(qsTr("Left D-pad buttons"), qsTr("D-pad"))
                t += row(qsTr("Thumbsticks, triggers, shoulder buttons"), qsTr("Sticks, LT / RT, LB / RB"))
                t += row(qsTr("Right menu / left menu"), qsTr("Start / Back"))
            }
            else {
                t += section(qsTr("Keyboard"))
                t += row(qsTr("Ctrl+Alt+Shift+Q"), qsTr("End the stream"))
                t += row(qsTr("Ctrl+Alt+Shift+E"), qsTr("End the stream and close VipleStream"))
                t += row(qsTr("Ctrl+Alt+Shift+S"), qsTr("Show or hide the performance overlay"))
                t += row(qsTr("Ctrl+Alt+Shift+X"), qsTr("Switch between windowed and full-screen"))
                t += row(qsTr("Ctrl+Alt+Shift+Z"), qsTr("Release or capture the mouse and keyboard"))
                t += row(qsTr("Ctrl+Alt+Shift+M"), qsTr("Switch the mouse between game mode and remote desktop mode"))
                t += row(qsTr("Ctrl+Alt+Shift+C"), qsTr("Show or hide the local mouse cursor"))
                t += row(qsTr("Ctrl+Alt+Shift+V"), qsTr("Type the clipboard text on the host"))
                t += row(qsTr("Ctrl+Alt+Shift+D"), qsTr("Minimize the stream window"))
                t += section(qsTr("Gamepad"))
                t += row(qsTr("Start+Select+L1+R1"), qsTr("End the stream"))
                t += row(qsTr("Hold Start"), qsTr("Use the gamepad as a mouse"))
            }
            return t + "</table>"
        }
        onAboutToShow: shortcutsText.text = build()

        ColumnLayout {
            Label {
                text: qsTr("Shortcuts while streaming")
                font.bold: true
                font.pointSize: 14
            }
            Label {
                id: shortcutsText
                textFormat: Text.RichText
                wrapMode: Text.Wrap
                Layout.maximumWidth: 760
            }
        }
    }

    NavigableDialog {
        id: addPcDialog
        property string label: qsTr("Enter the IP address of your host PC:")

        standardButtons: Dialog.Ok | Dialog.Cancel

        onOpened: {
            // Force keyboard focus on the textbox so keyboard navigation works
            editText.forceActiveFocus()
        }

        onClosed: {
            editText.clear()
        }

        onAccepted: {
            if (editText.text) {
                ComputerManager.addNewHostManually(editText.text.trim())
            }
        }

        ColumnLayout {
            Label {
                text: addPcDialog.label
                font.bold: true
            }

            TextField {
                id: editText
                Layout.fillWidth: true
                focus: true

                Keys.onReturnPressed: {
                    addPcDialog.accept()
                }

                Keys.onEnterPressed: {
                    addPcDialog.accept()
                }
            }
        }
    }

    // §LOGDROP：沒按允許或不允許就不算回答。Esc 關掉的話下次還會再問，使用者會以為已經拒絕。
    NavigableDialog {
        id: logDropConsentDialog
        closePolicy: Popup.NoAutoClose
        title: qsTr("Help improve VipleStream")

        function choose(allow) {
            LogDrop.setConsent(allow)
            close()
        }

        onOpened: {
            logDropAllowButton.forceActiveFocus(Qt.TabFocus)
        }

        ColumnLayout {
            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: qsTr("When a stream ends, or this program exits unexpectedly, anonymous logs are sent automatically. The content is the program's runtime log, the version, and the operating system. IP addresses, computer names, and the user name are hidden first. It does not include an account or personal data. Logs are stored in the developer's Google Drive. You can change this anytime on the Settings page.")
            }
        }

        footer: DialogButtonBox {
            Button {
                id: logDropDenyButton
                flat: true
                text: qsTr("Don't allow")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                Keys.onRightPressed: logDropAllowButton.forceActiveFocus(Qt.TabFocus)
                onClicked: logDropConsentDialog.choose(false)
            }
            Button {
                id: logDropAllowButton
                flat: true
                text: qsTr("Allow")
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                Keys.onLeftPressed: logDropDenyButton.forceActiveFocus(Qt.TabFocus)
                onClicked: logDropConsentDialog.choose(true)
            }
        }
    }

    // §VR-LAUNCHER：VR 串流／影片模式子行程異常結束時顯示錯誤（視窗的隱藏與叫回由外殼處理）
    Connections {
        target: VrLauncher

        function onFinished(exitCode, error) {
            // §REVIEW-1111：網路測試的子行程失敗由測試自己處理（重跑或顯示在狀態列），不要另外跳「VR 串流失敗」
            if (error !== "" && !VrNetBench.running) {
                vrErrorDialog.text = error
                vrErrorDialog.open()
            }
        }
    }

    // §VR-SHELL-LAUNCHING（2026-10-22 使用者：點了遊戲完全看不出有沒有按到，要等幾秒啟動畫面出來才知道）：
    // 頭盔 VR 介面裡一按下串流就蓋住整頁，直到子行程的 XR session 接手頭盔（或失敗、取消）。蓋住期間吃掉點擊與滾輪，
    // 不會重複啟動。往返時間太慢的對話框出現時先讓開（對話框自己會說明）。
    // §TIPS：同時隨機提示一條操作說明（怎麼結束串流的機會加倍）
    Rectangle {
        id: launchingOverlay
        // 掛在 Page 本身（不是 contentItem）底下：連工具列（返回、設定）一起蓋住
        parent: appContent
        z: 1000
        anchors.fill: parent
        visible: VrLauncher.shellActive && VrLauncher.launching && !VrLauncher.preflightWaiting
        color: "#E60D0F0B"

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onClicked: {/* swallow */}
            onWheel: function(wheel) { wheel.accepted = true }
        }

        Column {
            anchors.centerIn: parent
            width: parent.width - 120
            spacing: 24

            BusyIndicator {
                // §REVIEW-1111：不轉。轉圈的動畫讓整個介面以約 30 Hz 重畫、讀回、上傳到頭盔，
                // 正好和剛啟動的串流子行程搶同一顆 GPU；這個遮罩只需要一張靜態的畫面。
                running: false
                opacity: 0.6
                anchors.horizontalCenter: parent.horizontalCenter
                width: 96
                height: 96
            }
            Label {
                textFormat: Text.PlainText  // §REVIEW-1119：應用程式名稱來自遠端清單，不當成 HTML
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 26
                font.bold: true
                color: "#D4FF3A"
                // §VR-COMPAT-RETRY：主機回代碼 26 之後自動重開的那一次，說明為什麼又在啟動
                // §AUTO-RECONNECT：網路斷掉、正在等主機回來。句子跟桌面 client 的串流頁同一句
                text: VrLauncher.launchingReconnect
                      ? qsTranslate("StreamSegue", "Resuming %1...").arg(VrLauncher.launchingApp)
                      : VrLauncher.launchingRetry && VrLauncher.launchingApp !== ""
                      ? qsTr("Reopening %1 in a more compatible mode...").arg(VrLauncher.launchingApp)
                      : VrLauncher.launchingApp !== "" ? qsTr("Starting %1...").arg(VrLauncher.launchingApp)
                                                       : qsTr("Starting the stream...")
            }
            Label {
                visible: !VrLauncher.launchingReconnect
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 16
                color: "#C8CBB8"
                text: qsTr("The headset switches to the stream when it is ready. This can take a few seconds.")
            }
            Label {
                // §TIPS：每次啟動隨機一條，清單在 streaming/transitiontips.h；接手的串流行程在頭盔裡顯示同一條，看得完
                visible: text !== ""
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 18
                color: "#C8CBB8"
                text: VrLauncher.launchTip
            }
            Button {
                visible: VrLauncher.launchingReconnect
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Cancel")
                font.pointSize: 18
                onClicked: VrLauncher.cancelReconnect()
            }
        }
    }

    // §VR-HOST-ACTION（2026-12-07）：VR 串流被主機上的 Steam 對話框（授權合約等）擋下。倒數 3 秒後自動開這台主機的桌面，
    // 讓使用者用雷射指標處理；處理完自動回 VR（流程在 backend/hostactionflow.cpp）。桌面串流結束了 Steam 還在等時也用這一頁，
    // 改給「再開一次桌面」。「取消」＝請主機放棄這次啟動、回 App 清單。蓋住整頁、吃掉點擊，不會誤點到後面的遊戲
    Rectangle {
        id: hostActionOverlay
        parent: appContent
        z: 1001
        anchors.fill: parent
        readonly property bool prompting: HostActionFlow.stage === 1
        readonly property bool stillWaiting: HostActionFlow.stage === 3
        visible: prompting || stillWaiting
        color: "#F00D0F0B"

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onClicked: {/* swallow */}
            onWheel: function(wheel) { wheel.accepted = true }
        }

        Column {
            anchors.centerIn: parent
            width: parent.width - 160
            spacing: 28

            Label {
                textFormat: Text.PlainText  // 遊戲名稱來自主機的清單，不當成 HTML
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 26
                font.bold: true
                color: "#D4FF3A"
                text: qsTr("Steam on the host is waiting for you: %1 (%2)")
                          .arg(HostActionFlow.appName).arg(HostActionFlow.taskText)
            }
            Label {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 18
                color: "#C8CBB8"
                visible: !HostActionFlow.accountInUse  // 主機桌面上沒有對話框可以按
                text: hostActionOverlay.stillWaiting
                      ? qsTr("Steam is still waiting. Open the host desktop again to answer it with the laser pointer, or cancel.")
                      : qsTr("Opening the host desktop in %1 s so you can answer it with the laser pointer. VR comes back automatically when you are done.").arg(HostActionFlow.countdown)
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 40

                Button {
                    visible: hostActionOverlay.stillWaiting && HostActionFlow.accountInUse
                    text: qsTr("Start the game again")
                    font.pointSize: 18
                    onClicked: HostActionFlow.startAgain()
                }
                Button {
                    text: hostActionOverlay.stillWaiting ? qsTr("Open the host desktop") : qsTr("Open now")
                    font.pointSize: 18
                    onClicked: HostActionFlow.openDesktopNow()
                }
                Button {
                    text: qsTr("Cancel")
                    font.pointSize: 18
                    onClicked: HostActionFlow.cancel()
                }
            }
        }
    }

    // §VR-PLAYER：影片模式開片到第一張影像出來之前（網站影片要先經 yt-dlp 解析，約 2～3 秒）蓋住整頁，吃掉點擊與滾輪。
    // 2026-11-02 使用者回報：點了 VR 影片之後到播放器接手之間，介面還能點、容易誤觸。這段時間按 B＝取消（XrShell::back）
    Rectangle {
        id: playerLoadingOverlay
        parent: appContent
        z: 1000
        anchors.fill: parent
        visible: VrLauncher.shellActive && VrLauncher.running && !VrLauncher.streamRunning
        color: "#E60D0F0B"

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onClicked: {/* swallow */}
            onWheel: function(wheel) { wheel.accepted = true }
        }

        Column {
            anchors.centerIn: parent
            width: parent.width - 120
            spacing: 24

            // §REVIEW-1111：這個遮罩的 visible 在整段影片播放期間都是 true（播放器接手後只是不再貼介面圖層，QML 這邊
            // 不知道）。轉圈動畫會讓頭盔介面每 33 ms 重畫一次並同步讀回整個畫面，影片播幾小時就做幾小時。
            // 轉圈最多轉 20 秒（正常幾秒內播放器就接手了），之後停住；遮罩與文字照留。
            Timer {
                id: playerLoadingSpinLimit
                interval: 20000
                running: playerLoadingOverlay.visible
                onRunningChanged: if (running) playerLoadingSpinner.spin = true
                onTriggered: playerLoadingSpinner.spin = false
            }
            BusyIndicator {
                id: playerLoadingSpinner
                property bool spin: true
                running: playerLoadingOverlay.visible && spin
                anchors.horizontalCenter: parent.horizontalCenter
                width: 96
                height: 96
            }
            Label {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 26
                font.bold: true
                color: "#D4FF3A"
                text: qsTr("Opening the video...")
            }
            Label {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pointSize: 16
                color: "#C8CBB8"
                text: qsTr("Press B to cancel.")
            }
        }
    }

    // §VR-LAUNCHER：VR 串流的錯誤。只有「確定」（ErrorMessageDialog 的 Help 鈕會連到上游 wiki，跟這裡無關）
    NavigableMessageDialog {
        id: vrErrorDialog
        standardButtons: Dialog.Ok
    }

    // §VR-PREFLIGHT：開 VR 串流前到主機的往返時間太慢時的說明與選擇。它自己看 VrLauncher 的狀態開關，
    // 這裡只要有這一個實例
    VrPreflightDialog {
        id: vrPreflightDialog
    }
}