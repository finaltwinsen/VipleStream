import QtQuick 2.9
// §UI-MENU-1201：TapHandler／PointerDevice 是 2.12 起才有；用限定名稱匯入，這一頁其他型別的版本不變
import QtQuick 2.15 as QQ
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3

import ComputerModel 1.0

import ComputerManager 1.0
import StreamingPreferences 1.0
import SystemProperties 1.0
import SdlGamepadKeyNavigation 1.0
import VrLauncher 1.0

import "HostText.js" as HostText

CenteredGridView {
    property ComputerModel computerModel : createModel()

    // Bold variant pushes the grid into cover-story territory with
    // ~35% bigger host cards; Safe keeps the original tight grid.
    readonly property bool bold: StreamingPreferences.designVariant == StreamingPreferences.DV_BOLD
    // §REVIEW-1215 R051：computerModel 變動時遞增，推動橫幅重新計算 featuredComputerIndex()
    property int heroRevision: 0

    id: pcGrid
    focus: true
    activeFocusOnTab: true
    topMargin: 20
    bottomMargin: 5
    cellWidth: bold ? 420 : 310
    cellHeight: bold ? 440 : 330
    objectName: qsTr("Computers")

    Component.onCompleted: {
        // Don't show any highlighted item until interacting with them.
        // We do this here instead of onActivated to avoid losing the user's
        // selection when backing out of a different page of the app.
        currentIndex = -1
    }

    // Note: Any initialization done here that is critical for streaming must
    // also be done in CliStartStreamSegue.qml, since this code does not run
    // for command-line initiated streams.
    StackView.onActivated: {
        // Setup signals on CM
        ComputerManager.computerAddCompleted.connect(addComplete)

        // Highlight the first item if a gamepad is connected
        if (currentIndex === -1 && SdlGamepadKeyNavigation.getConnectedGamepads() > 0) {
            currentIndex = 0
        }
    }

    StackView.onDeactivating: {
        ComputerManager.computerAddCompleted.disconnect(addComplete)
        // §UI-MENU-1201：換頁（進 App 清單、設定、串流）時把開著的選單關掉，回來時不會殘留
        closeOpenMenu("page-hidden")
        hostWaitDialog.cancelWait("page-hidden")
        hostOfflineDialog.close()
    }

    // ── §UI-MENU-1201：右鍵選單的開關集中在這裡 ───────────────────────────────────────────
    // 同一時間只會有一個選單開著；清單結構一變（增刪、重排）就關掉，不會開在「已經換成別台」的卡片上
    property var openMenu: null
    property string openMenuUuid: ""

    function noteMenuOpened(menu, uuid) {
        if (openMenu && openMenu !== menu) {
            openMenu.closeFor("another-menu")
        }
        openMenu = menu
        openMenuUuid = uuid
    }

    function closeOpenMenu(reason) {
        if (openMenu) {
            openMenu.closeFor(reason)
        }
        openMenu = null
        openMenuUuid = ""
    }

    Connections {
        target: computerModel
        function onModelAboutToBeReset() { pcGrid.closeOpenMenu("list-reset") }
        function onRowsAboutToBeInserted() { pcGrid.closeOpenMenu("list-changed") }
        function onRowsAboutToBeRemoved() { pcGrid.closeOpenMenu("list-changed") }
        function onRowsAboutToBeMoved() { pcGrid.closeOpenMenu("list-changed") }
        // §REVIEW-1215 R051：featuredComputerIndex()／nameAt() 是 Q_INVOKABLE，
        // QML binding 不會追蹤，靠這些 signal 推動 heroRevision 重算橫幅
        function onDataChanged() { pcGrid.heroRevision++ }
        function onModelReset() { pcGrid.heroRevision++ }
        function onRowsInserted() { pcGrid.heroRevision++ }
        function onRowsRemoved() { pcGrid.heroRevision++ }
        function onRowsMoved() { pcGrid.heroRevision++ }
        function onLayoutChanged() { pcGrid.heroRevision++ }
    }

    // §UI-DESKTOP-MODE：平面視窗才走「點主機直接串流桌面」。頭盔（融合清單）、VR 介面、舊的 VR 模式維持原本的
    // 「進 App 清單、自動開 Desktop」（AppModel 會把 Desktop 標成直接啟動）
    function desktopModeAllowed() {
        return !VrLauncher.available && !VrLauncher.shellActive && !VrLauncher.vrMode
    }

    // listOnly（§HOST-ASLEEP）：只回到清單，不要自動開直接啟動的 app
    function pushAppView(st, showHidden, listOnly) {
        var component = Qt.createComponent("AppView.qml")
        // §UI-HIDE-SELF：主機頁的序號要換成 ComputerManager 的序號（AppModel 用完整清單）
        // hostClickMs：雙擊主機時第二下不要在 App 清單上開 app（見 AppView.clickTooSoon）
        var props = {"computerIndex": st.managerIndex, "objectName": st.name, "hostClickMs": Date.now()}
        if (showHidden) {
            props.showHiddenGames = true
        }
        if (listOnly) {
            props.showGames = true
        }
        var appView = component.createObject(stackView, props)
        stackView.push(appView)
    }

    // §UI-DESKTOP-MODE：DesktopLaunchSegue 換成下一頁（串流、結束舊 app、App 清單）時用這個建，頁面的 QML context
    // 掛在這一頁（一直在堆疊底部）下面，連線畫面銷毀時不會跟著失效
    function createPage(url, props) {
        var component = Qt.createComponent(url)
        if (component.status !== Component.Ready) {
            console.error("[VIPLE-UI-DESKTOP] cannot load " + url + ": " + component.errorString())
        }
        return component.createObject(stackView, props)
    }

    function showToast(parentItem, text) {
        var toast = Qt.createQmlObject('import QtQuick.Controls 2.2; ToolTip {}', parentItem, '')
        toast.timeout = 6000
        toast.text = text
        // 主機名稱來自網路，不當成 HTML（同 StreamSegue 的 toast）
        if (toast.contentItem) {
            toast.contentItem.textFormat = Text.PlainText
        }
        // 太長就換行：提示會吃掉落在它上面的點擊，一行橫過整個視窗會蓋住工具列兩側的按鈕。
        // x 的預設綁定用的是不換行的寬度，要自己置中
        if (toast.implicitWidth > 480) {
            toast.width = 480
            toast.x = (parentItem.width - toast.width) / 2
        }
        var reminder = stackView.hostReminder
        if (reminder && reminder.visible) {
            toast.y = reminder.y + reminder.height + 6
        }
        toast.visible = true
        return toast
    }

    // ── §HOST-OUTDATED：主機的 VipleStream Server 比這個 app 舊 ─────────────────────────────
    // 卡片上的標記與選單項目看 model.hostOutdated；這裡是進入主機時的提示，和選單開的說明
    property var outdatedReminded: ({})   // 提醒過的主機 UUID：同一次執行、同一台只提醒一次

    // 一次換完全部佔位符：.arg() 逐個換，主機名稱（對方自己報的）裡若有 "%2" 之類的字，後面的值會填錯位置
    function fillPlaceholders(text, values) {
        return text.replace(/%([1-9])/g, function(match, n) { return n <= values.length ? values[n - 1] : match })
    }

    // 換頁之後才呼叫，不會延後進入。掛在 stackView 上：桌面模式的連線畫面很快就會換掉，提示不能跟著它消失
    function remindIfOutdated(uuid) {
        var st = computerModel.hostState(uuid)
        if (!st.found || !st.outdated || !st.paired || outdatedReminded[uuid]) {
            return
        }
        outdatedReminded[uuid] = true
        stackView.hostReminder = showToast(stackView, fillPlaceholders(qsTr("%1 is running an older VipleStream Server (%2). Update the host to use new features."),
                                                                       [st.name, st.versionText]))
    }

    function showOutdatedHelp(uuid) {
        var st = computerModel.hostState(uuid)
        if (!st.found || !st.outdated) {
            return   // 選單開著的時候剛好更新好了
        }
        hostOutdatedDialog.text = fillPlaceholders(
                    qsTr("%1 is running an older VipleStream Server than this app.\n\nHost: %2\nThis app: %3\n\nStreaming still works, but new features need the host to be updated. On the host, open the menu of the VipleStream icon in the notification area and choose \"Check for updates...\", or download the latest version from %4."),
                    [st.name, st.versionText, SystemProperties.versionString, "github.com/finaltwinsen/VipleStream/releases"])
        hostOutdatedDialog.open()
    }

    function startDesktopMode(uuid, st, via) {
        console.warn("[VIPLE-UI-DESKTOP] activate host=" + st.name + " via=" + via + " apps=" + st.appListCount)
        var component = Qt.createComponent("DesktopLaunchSegue.qml")
        var segue = component.createObject(stackView, {
                                               "computerIndex": st.managerIndex,
                                               "hostUuid": uuid,
                                               "hostName": st.name,
                                               // §REVIEW-1215 R051：等待期間主機清單重排時，DesktopLaunchSegue 用 UUID 重查最新序號
                                               "hostStateFn": function(u) { return computerModel.hostState(u) },
                                               "pageFactory": createPage,
                                               "showToast": showToast,
                                               // §HOST-ASLEEP：喚醒後照平常點主機的流程（桌面模式＝接著開桌面）
                                               "showOffline": function(u) { showHostOffline(u, null, "desktop-launch") },
                                               "showError": function(text) {
                                                   errorDialog.text = text
                                                   errorDialog.helpText = ""
                                                   errorDialog.open()
                                               }
                                           })
        // 不跑轉場動畫：轉場那 200 ms 沒有意義，而且連線畫面本來就是過場
        stackView.push(segue, StackView.Immediate)
    }

    // §HOST-ASLEEP（2026-12-17）：使用者在這台主機的頁面（遊戲清單、影片頁、桌面模式的連線畫面）時它離線了。那一頁先
    // 回到主機清單，再呼叫這裡說明並問要不要喚醒。不自動喚醒：頭盔放著不管時，主機會一睡著就被叫醒、永遠睡不了。
    // returnToApps：非 null＝喚醒後回到遊戲清單（{showHidden}）；null＝照平常點主機的流程
    function showHostOffline(uuid, returnToApps, why) {
        var st = computerModel.hostState(uuid)
        if (!st.found) {
            return
        }
        console.warn("[VIPLE-UI-HOST] host went offline host=" + st.name + " on=" + why + " wakeable=" + st.wakeable +
                     " certMismatch=" + st.certMismatch)
        hostOfflineDialog.uuid = uuid
        hostOfflineDialog.hostName = st.name
        hostOfflineDialog.wakeable = st.wakeable
        hostOfflineDialog.certMismatch = st.certMismatch
        hostOfflineDialog.returnToApps = returnToApps
        hostOfflineDialog.open()
    }

    // §HOST-ASLEEP：喚醒之後回到那台的遊戲清單。不走 activateHost：桌面模式會直接開串流，遊戲清單也會自動開直接啟動的
    // app——使用者是在清單上被打斷的，要回到清單自己選
    function returnToAppList(uuid, returnToApps) {
        var st = computerModel.hostState(uuid)
        if (st.found && st.online && st.paired && st.serverSupported) {
            console.warn("[VIPLE-UI-HOST] back to the app list host=" + st.name)
            pushAppView(st, returnToApps.showHidden === true, true)
        }
        else {
            activateHost(uuid, "after-wait")
        }
    }

    // 點主機卡片（滑鼠左鍵、觸控、Enter、手把 A、橫幅）一律走這裡。不會打開右鍵選單
    function activateHost(uuid, via) {
        closeOpenMenu("host-activated")
        var st = computerModel.hostState(uuid)
        if (!st.found) {
            return
        }
        console.warn("[VIPLE-UI-HOST] activate host=" + st.name + " via=" + via + " online=" + st.online +
                     " unknown=" + st.statusUnknown + " paired=" + st.paired + " desktopMode=" + st.directLaunchDesktop +
                     " default=" + StreamingPreferences.defaultDesktopMode)

        if (!st.online && st.certMismatch) {
            // §REVIEW-1223 U1：主機的身分和配對時不同（重裝過、或憑證重建過），光等不會好。說明原因，讓使用者選重新配對、刪除或喚醒
            showHostOffline(uuid, null, "host-list")
            return
        }

        if (st.statusUnknown || !st.online) {
            // §UI-MENU-1201：原本離線（含剛啟動、狀態還沒問到的「未知」）時左鍵會直接打開右鍵選單——
            // 這就是「左鍵跳出右鍵選單」最常見的來源。改成等它上線（能喚醒的先送喚醒封包），上線後照常進入
            hostWaitDialog.startWait(uuid, st)
            return
        }

        if (!st.serverSupported) {
            errorDialog.text = qsTr("The version of GeForce Experience on %1 is not supported by this build of VipleStream. You must update VipleStream to stream from %1.").arg(st.name)
            errorDialog.helpText = ""
            errorDialog.open()
        }
        else if (st.paired) {
            if ((st.directLaunchDesktop || StreamingPreferences.defaultDesktopMode) && desktopModeAllowed()) {
                startDesktopMode(uuid, st, via)
            }
            else {
                pushAppView(st, false)
            }
            remindIfOutdated(uuid)
        }
        else {
            var pin = computerModel.generatePinString()

            // Kick off pairing in the background
            // §REVIEW-1213 U401#1：記下這一次的序號；取消後立刻重配時，上一次晚到的結果帶的是舊序號，不會關掉新的 PIN
            pairDialog.pairToken = computerModel.pairComputer(st.index, pin)

            // Display the pairing dialog
            // §REVIEW-1104：新的一次配對清掉上次的取消旗標（舊結果已由序號擋掉，不會吃到這個旗標）
            pairDialog.pairingCancelled = false
            pairDialog.pin = pin
            pairDialog.open()
        }
    }

    function pairingComplete(error, token)
    {
        // §REVIEW-1213 U401#1：不是目前這一次的結果（取消後又重配，上一次的才回來）一律不理
        if (token !== pairDialog.pairToken) {
            return
        }
        // §REVIEW-1104：使用者已取消配對時，晚到的結果不要再改畫面或跳出錯誤
        if (pairDialog.pairingCancelled) {
            pairDialog.pairingCancelled = false
            return
        }

        // Close the PIN dialog
        // §REVIEW-1104：程式關掉對話框也會送 rejected，不要把這次完成誤判成使用者取消
        pairDialog.closingAfterComplete = true
        pairDialog.close()
        pairDialog.closingAfterComplete = false

        // Display a failed dialog if we got an error
        if (error !== undefined) {
            errorDialog.text = error
            errorDialog.helpText = ""
            errorDialog.open()
        }
    }

    function addComplete(success, detectedPortBlocking)
    {
        if (!success) {
            errorDialog.text = qsTr("Unable to connect to the specified PC.")

            if (detectedPortBlocking) {
                errorDialog.text += "\n\n" + qsTr("This PC's Internet connection is blocking VipleStream. Streaming over the Internet may not work while connected to this network.")
            }
            else {
                errorDialog.helpText = qsTr("Click the Help button for possible solutions.")
            }

            errorDialog.open()
        }
    }

    function createModel()
    {
        var model = Qt.createQmlObject('import ComputerModel 1.0; ComputerModel {}', parent, '')
        model.initialize(ComputerManager)
        model.pairingCompleted.connect(pairingComplete)
        model.connectionTestCompleted.connect(testConnectionDialog.connectionTestComplete)
        return model
    }

    Row {
        anchors.centerIn: parent
        spacing: 5
        visible: pcGrid.count === 0

        BusyIndicator {
            id: searchSpinner
            visible: StreamingPreferences.enableMdns
            // §REVIEW-1215 R051：不修——Material 的 BusyIndicator 停轉就整個透明，頭盔介面會完全沒有進行中的指示
            running: visible
        }

        Label {
            height: searchSpinner.height
            elide: Label.ElideRight
            text: StreamingPreferences.enableMdns ? qsTr("Searching for compatible hosts on your local network...")
                                                  : qsTr("Automatic PC discovery is disabled. Add your PC manually.")
            font.pointSize: 20
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.Wrap
        }
    }

    model: computerModel

    // Helper: open the featured host via the same pipeline a tile
    // click would. Called by the Bold hero banner.
    // §REVIEW-1215 R051：橫幅用 heroRevision 當依賴，避免 Q_INVOKABLE 呼叫不建立 model signal 依賴
    function featuredNameForRevision(rev) {
        if (rev < 0) return "";
        return computerModel.nameAt(computerModel.featuredComputerIndex());
    }

    function activateFeatured() {
        var idx = computerModel.featuredComputerIndex();
        if (idx < 0) return;
        // Re-dispatch to the delegate's onClicked logic by finding
        // its index and forcing focus + click. Simpler: inline the
        // branching here — the delegate logic is small.
        // Unfortunately we don't have direct access to `model` at
        // this level; emulate by pulling the session directly.
        // For now, just push AppView if the featured host is online
        // + paired (the common case); anything else falls through
        // to the grid for the user to click manually.
        // (Emulating onPressAndHold / context menu not supported
        // here — that still requires a tile click.)
        pcGrid.currentIndex = idx;
        if (pcGrid.currentItem) {
            pcGrid.currentItem.clicked();
        }
    }

    // VipleStream §01 Bold cover banner — a magazine masthead that
    // sits above the host grid when the design variant is DV_BOLD,
    // giving the screen the "HOSTS / LOCAL NETWORK" editorial look
    // from the Claude-Design mock.  Collapses to zero height on Safe.
    //
    // GridView.header is a Component rendered flush at the top,
    // full-width, above the first grid row. Scrolls with content.
    header: Component {
        Rectangle {
            id: heroBanner
            visible: pcGrid.bold && pcGrid.count > 0
            // §HERO-FIT：頁首從左邊距之後開始排，寬度要扣掉兩側邊距，不然右緣會超出畫面
            width: pcGrid.width - pcGrid.leftMargin - pcGrid.rightMargin
            // Tucks flush against the grid when Bold, invisible + 0-height
            // on Safe so the existing grid layout is completely undisturbed.
            height: visible ? 260 : 0
            color: "#0D0F0B"   // ink

            property string featuredName:
                visible ? pcGrid.featuredNameForRevision(pcGrid.heroRevision) : ""

            // Responsive breakpoint — narrow window (PC window resized
            // to portrait-ish, Android tablet-portrait if we ever
            // reuse this) gets compact type + the tape/pip/pip-side
            // accessories collapse so they don't spill over.
            readonly property bool wide: width > 700

            MouseArea {
                anchors.fill: parent
                cursorShape: heroBanner.featuredName !== "" ? Qt.PointingHandCursor : Qt.ArrowCursor
                onClicked: pcGrid.activateFeatured()
                hoverEnabled: true
            }

            // Diagonal stripe pattern tiled across the banner.
            Image {
                anchors.fill: parent
                source: "qrc:/res/vs_diag_stripe.svg"
                fillMode: Image.Tile
                sourceSize: Qt.size(24, 24)
                opacity: 0.65
            }
            // Gradient wash so content reads against the stripes.
            Rectangle {
                anchors.fill: parent
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#CC0D0F0B" }
                    GradientStop { position: 0.4; color: "#550D0F0B" }
                    GradientStop { position: 1.0; color: "#CC0D0F0B" }
                }
            }

            // Top-left meta + ◤ HOSTS masthead
            Column {
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.leftMargin: 32
                anchors.topMargin: 22
                spacing: 6

                Text {
                    text: "◤ " + qsTr("HOSTS")
                    font.family: "Space Grotesk"
                    font.pointSize: heroBanner.wide ? 34 : 24
                    font.bold: true
                    font.letterSpacing: -1.4
                    color: "#D4FF3A"   // lime
                }
                Text {
                    text: qsTr("LOCAL NETWORK") + " · " +
                          new Date().toLocaleString(Qt.locale(StreamingPreferences.uiLocaleName()), "ddd HH:mm").toUpperCase()
                    font.family: "IBM Plex Mono"
                    font.pointSize: 10
                    font.letterSpacing: 1.8
                    color: "#8B8E7E"    // mute
                }
                // Mono stat strip — network + found count. Gives the
                // cover a data-dense feel matching the §01 mock.
                Text {
                    text: (StreamingPreferences.enableMdns ? qsTr("MDNS ON") : qsTr("MDNS OFF")) +
                          "   ·   " +
                          pcGrid.count + " " + qsTr("FOUND") +
                          "   ·   " +
                          (heroBanner.featuredName !== ""
                              ? qsTr("READY TO LAUNCH")
                              : qsTr("NO PAIRED HOST"))
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.6
                    color: heroBanner.featuredName !== "" ? "#D4FF3A" : "#FF5A4E"
                }
            }

            // Bottom-left: featured host name as cover-story display
            // type (§01 Bold mock). Clickable via the outer MouseArea.
            Column {
                anchors.left: parent.left
                anchors.bottom: parent.bottom
                anchors.leftMargin: 32
                anchors.bottomMargin: 20
                spacing: 4
                // Leave room for tape on wide windows; on narrow
                // windows (no tape) the column can use the full width.
                width: (heroBanner.wide ? heroBanner.width - 380
                                        : heroBanner.width - 64)

                Text {
                    text: qsTr("FEATURED") + " · 01 / " + ("0" + pcGrid.count).slice(-2)
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.8
                    color: "#D4FF3A"
                }
                Text {
                    visible: heroBanner.featuredName !== ""
                    text: heroBanner.featuredName
                    // §REVIEW-1127 qt_ui #2：主機名稱由 server 自報，不可當 rich text 解讀
                    textFormat: Text.PlainText
                    font.family: "Space Grotesk"
                    // Cover-story on wide, chunky headline on narrow.
                    font.pointSize: heroBanner.wide ? 46 : 28
                    font.bold: true
                    font.letterSpacing: heroBanner.wide ? -2.4 : -1.2
                    color: "#F2F5E1"
                    width: parent.width
                    elide: Text.ElideRight
                }
                Text {
                    visible: heroBanner.featuredName === ""
                    text: qsTr("PICK A HOST TO CONNECT")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 11
                    font.letterSpacing: 2.0
                    color: "#F2F5E1"
                }
            }

            // Rotated tape sticker, top-right — editorial accent.
            // Hidden on narrow windows because its rotation + negative
            // margin would clip or overflow the hero.
            Rectangle {
                visible: heroBanner.wide
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.rightMargin: -6
                anchors.topMargin: 64
                width: Math.max(260, heroTapeText.implicitWidth + 40)
                height: 36
                color: "#F2F5E1"
                rotation: -3
                transformOrigin: Item.Center

                Text {
                    id: heroTapeText
                    anchors.centerIn: parent
                    text: qsTr("STREAM · PATCH · 2026")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 11
                    font.bold: true
                    font.letterSpacing: 3.0
                    color: "#0D0F0B"
                }
            }

            // Small lime live-pip top-right above the tape — also wide-only
            // since on narrow there's no tape to anchor against.
            Rectangle {
                id: heroLivePip
                visible: heroBanner.wide
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.rightMargin: 28
                anchors.topMargin: 28
                width: 12; height: 12; radius: 2
                color: "#D4FF3A"
                SequentialAnimation on opacity {
                    // §PERF-1113：橫幅預設（DV_SAFE）是隱藏的，這個頁面又一直在 StackView 最底層；動畫不看可見與否，
                    // 每個 tick 都改 opacity、要求重畫（頭盔 VR 介面＝每秒 30 張重畫＋讀回＋上傳）。只在真的看得到時跑
                    // （visible 讀到的是含父項的有效可見）；頭盔 VR 介面上一律不跑，理由同 §REVIEW-1111 的 BusyIndicator
                    running: heroLivePip.visible && !VrLauncher.shellActive
                    loops: Animation.Infinite
                    NumberAnimation { from: 1.0; to: 0.35; duration: 900 }
                    NumberAnimation { from: 0.35; to: 1.0; duration: 900 }
                }
            }
        }
    }

    delegate: NavigableItemDelegate {
        width: pcGrid.bold ? 410 : 300
        height: pcGrid.bold ? 430 : 320
        grid: pcGrid

        property alias pcContextMenu : pcContextMenuLoader.item

        // VipleStream editorial host card. Preserves the same state
        // bindings as before (online / paired / statusUnknown) but
        // renders them in the §01 Safe PcList mock style: §NN index
        // badge, status dot + monospace label in the corner, thin
        // hairline between the icon "box art" region and the name.

        // Top meta strip: §NN index on the left, status dot + label on the right
        Item {
            id: pcMetaBar
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: 10
            height: 14
            z: 2

            Text {
                id: pcIndexLabel
                text: "§ " + (index < 9 ? "0" + (index + 1) : (index + 1))
                font.family: "IBM Plex Mono"
                font.pointSize: 9
                font.letterSpacing: 1.4
                color: "#8B8E7E"    // vs mute
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
            }

            Row {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: 6

                // Status dot — lime/danger/mute depending on state
                Rectangle {
                    id: pcStatusDot
                    width: 8; height: 8; radius: 1
                    visible: !model.statusUnknown
                    color: !model.online && !model.certMismatch ? "#8B8E7E"     // mute / offline
                          : !model.online || !model.paired ? "#FF5A4E"     // danger / unpaired（含身分和配對時不同）
                                                   : "#D4FF3A"     // lime / ready
                    anchors.verticalCenter: parent.verticalCenter
                }

                Text {
                    id: pcStatusLabel
                    visible: !model.statusUnknown
                    // §REVIEW-1223 U1：身分和配對時不同就是要重新配對，不顯示成「離線」（點下去有說明）
                    text: !model.online && !model.certMismatch ? qsTr("OFFLINE")
                        : !model.online || !model.paired ? qsTr("UNPAIRED")
                                          : qsTr("READY")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.4
                    color: !model.online && !model.certMismatch ? "#8B8E7E"
                         : !model.online || !model.paired ? "#FF5A4E"
                                           : "#D4FF3A"
                    anchors.verticalCenter: parent.verticalCenter
                }

                // VipleStream H.5: capability badge.  Visible only when the
                // peer's /serverinfo carried <VipleStreamProtocol>.
                // Vanilla Sunshine / GFE → no badge (still works, just no
                // VipleStream-only affordances). Sits to the right of the
                // status label so the meta bar reads "DESKTOP-XXX • READY • V".
                //
                // v1.2.105: kept deliberately simple — earlier draft had an
                // attached ToolTip + HoverHandler with a custom `hovered`
                // property; that combo dangled on stack pop (Settings →
                // back) and corrupted the PcView's render state, breaking
                // the toolbar's `+ Add PC` visibility binding too.  The
                // badge now is a pure visual chip with zero behaviour.
                Rectangle {
                    visible: model.isVipleStreamPeer === true
                    width: vipleBadgeText.implicitWidth + 8
                    height: 14
                    radius: 0
                    color: "#1F2916"           // ink3
                    border.color: "#D4FF3A"    // lime
                    border.width: 1
                    anchors.verticalCenter: parent.verticalCenter

                    Text {
                        id: vipleBadgeText
                        anchors.centerIn: parent
                        text: "V"
                        font.family: "IBM Plex Mono"
                        font.pointSize: 8
                        font.bold: true
                        font.letterSpacing: 0.8
                        color: "#D4FF3A"
                    }
                }

                // §UI-MULTILINK-BADGE（2026-10-29）：這台主機開了 VR 多連線（server 的 vr_multilink 沒關、/serverinfo 帶
                // VIPLE_VR_SERVER_CAP_MULTILINK）。和 "V" 同樣是純視覺標籤，不掛任何行為（見上面 v1.2.105 的說明）
                Rectangle {
                    visible: model.multiLink === true
                    width: multiLinkBadgeText.implicitWidth + 8
                    height: 14
                    radius: 0
                    color: "#1F2916"           // ink3
                    border.color: "#D4FF3A"    // lime
                    border.width: 1
                    anchors.verticalCenter: parent.verticalCenter

                    Text {
                        id: multiLinkBadgeText
                        anchors.centerIn: parent
                        text: qsTr("MULTI-LINK")
                        font.family: "IBM Plex Mono"
                        font.pointSize: 8
                        font.bold: true
                        font.letterSpacing: 0.8
                        color: "#D4FF3A"
                    }
                }
            }
        }

        // "Box art" area — the desktop icon sits inside an ink2 panel.
        // Bold variant gives it more vertical real estate so the
        // host card reads as a magazine cover, with a subtle diag
        // stripe pattern layered in so every tile carries the §01
        // Bold signature.
        Rectangle {
            id: pcBoxArt
            anchors.top: pcMetaBar.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.topMargin: 8
            height: pcGrid.bold ? 300 : 200
            color: "#14170F"                 // ink2
            border.color: "#2D3127"          // line2
            border.width: 1
            radius: 0

            // Bold-only diag stripe backing. Sits under the pcIcon so
            // real icon art (if we ever wire one) stays legible; the
            // stripe reads through the margin. Safe: invisible,
            // original flat ink2 surface.
            Image {
                anchors.fill: parent
                anchors.margins: 1   // keep the 1px line2 border clean
                visible: pcGrid.bold
                source: "qrc:/res/vs_diag_stripe_overlay.svg"
                fillMode: Image.Tile
                sourceSize: Qt.size(24, 24)
                opacity: 0.55
            }

            Image {
                id: pcIcon
                anchors.centerIn: parent
                source: "qrc:/res/desktop_windows-48px.svg"
                sourceSize { width: pcGrid.bold ? 200 : 140; height: pcGrid.bold ? 200 : 140 }
                opacity: model.online ? 1.0 : 0.55
            }

            Image {
                id: stateIcon
                anchors.centerIn: parent
                visible: !model.statusUnknown && (!model.online || !model.paired)
                source: !model.online && !model.certMismatch ? "qrc:/res/warning_FILL1_wght300_GRAD200_opsz24.svg" : "qrc:/res/baseline-lock-24px.svg"
                sourceSize {
                    width: !model.online ? 60 : 56
                    height: !model.online ? 60 : 56
                }
            }

            BusyIndicator {
                id: statusUnknownSpinner
                anchors.centerIn: parent
                width: 60; height: 60
                visible: model.statusUnknown
                // §REVIEW-1215 R051：不修——理由同 searchSpinner（這一格沒有別的指示）
                running: visible
            }

            // §HOST-OUTDATED：主機比這個 app 舊。蓋在圖示區下緣，卡片高度不變。跟上面的 "V" 一樣是純視覺，
            // 不掛任何行為（見 v1.2.105 的說明），點擊照舊落在卡片上；說明在右鍵選單的 "How to Update the Host"
            Rectangle {
                visible: model.hostOutdated === true
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: 1   // 留住外框
                height: pcOutdatedText.implicitHeight + 13
                color: "#0D0F0B"     // ink

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    height: 1
                    color: "#FFB347"
                }

                Text {
                    id: pcOutdatedText
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    anchors.bottomMargin: 6
                    text: qsTr("Update the host to use new features")
                    textFormat: Text.PlainText
                    font.pointSize: 10
                    color: "#FFB347"
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
            }
        }

        // Hairline divider
        Rectangle {
            id: pcDivider
            anchors.top: pcBoxArt.bottom
            anchors.topMargin: 10
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            height: 1
            color: "#1F2219"    // vs line
        }

        Label {
            id: pcNameText
            text: model.name
            // §REVIEW-1127 qt_ui #2：主機名稱在未配對時就從明文 /serverinfo 來，不當成 HTML（<img> 會載入遠端圖片）
            textFormat: Text.PlainText

            anchors.top: pcDivider.bottom
            anchors.topMargin: 6
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.bottom: parent.bottom
            // 底部留 22px 給 serverVersion 小字（isVipleStreamPeer 時才顯示）
            anchors.bottomMargin: model.isVipleStreamPeer ? 22 : 4
            // Bold: cover-story display type. Safe: editorial heading.
            font.pointSize: pcGrid.bold ? 26 : 18
            font.family: "Space Grotesk"
            font.bold: true
            font.letterSpacing: pcGrid.bold ? -0.8 : -0.4
            color: "#F2F5E1"    // vs paper
            horizontalAlignment: Text.AlignLeft
            verticalAlignment: Text.AlignTop
            wrapMode: Text.Wrap
            elide: Text.ElideRight
        }

        // VipleStream server build version（只在 VipleStream-Server 主機顯示）
        Text {
            id: pcServerVersionText
            // §HOST-OUTDATED：很舊的 server 不報版號，比這個 app 舊時顯示 "?"
            visible: model.isVipleStreamPeer && (model.serverVersion !== "" || model.hostOutdated === true)
            text: !visible ? "" : model.serverVersion !== "" ? ("v" + model.serverVersion) : "?"
            textFormat: Text.PlainText  // §REVIEW-1213 M8：版號是主機（未配對也會顯示）給的字串，AutoText 會當 HTML（<img> 對外載入）

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 7

            font.family: "IBM Plex Mono"
            font.pointSize: 9
            color: model.hostOutdated === true ? "#FFB347"
                                               : "#7A8A5A"    // muted olive，呼應 vs 配色
            horizontalAlignment: Text.AlignLeft
            elide: Text.ElideRight
        }

        Loader {
            id: pcContextMenuLoader
            // §PERF-1113：選單用到才建（理由同 AppView.qml 的 appContextMenuLoader），由 openContextMenu() 第一次
            // 呼叫時建。不可加回 asynchronous（active 設好當下 item 就要在），開過就留著、不在關閉時卸載
            active: false
            sourceComponent: NavigableMenu {
                id: pcContextMenu
                initiator: pcContextMenuLoader.parent
                MenuItem {
                    text: qsTr("PC Status: %1").arg(model.online ? qsTr("Online") : qsTr("Offline"))
                    font.bold: true
                    enabled: false
                }
                NavigableMenuItem {
                    text: qsTr("View All Apps")
                    onTriggered: {
                        var component = Qt.createComponent("AppView.qml")
                        // §UI-HIDE-SELF：主機頁的序號要換成 ComputerManager 的序號（AppModel 用完整清單）
                        // §REVIEW-1215 R051：同 pushAppView，帶上點擊時間讓 AppView 吞掉選單這一擊造成的第二下
                        var appView = component.createObject(stackView, {"computerIndex": computerModel.managerIndex(index),
                                                                         "objectName": model.name,
                                                                         "showHiddenGames": true,
                                                                         "hostClickMs": Date.now()})
                        stackView.push(appView)
                        pcGrid.remindIfOutdated(model.uuid)
                    }
                    visible: model.online && model.paired
                }
                NavigableMenuItem {
                    text: qsTr("Wake PC")
                    onTriggered: computerModel.wakeComputer(index)
                    visible: !model.online && model.wakeable
                }
                NavigableMenuItem {
                    text: StreamingPreferences.autoWakeOnLan
                          ? qsTr("Auto Wake-on-LAN: ON")
                          : qsTr("Auto Wake-on-LAN: OFF")
                    onTriggered: {
                        // VipleStream §K.X auto-wake fix — toggle now actually
                        // gates BOTH (a) /serverinfo polling cadence on offline
                        // hosts (was 3 s burst, now 60 s when OFF — see
                        // PcMonitorThread::run) AND (b) the OFF→ON transition
                        // explicitly fires magic packets to all wakeable
                        // offline hosts so the toggle's "ON" promise of
                        // "PCs grid wakes my hosts" is independent of NIC
                        // pattern-match WoL behavior.
                        var was_off = !StreamingPreferences.autoWakeOnLan
                        StreamingPreferences.autoWakeOnLan = !StreamingPreferences.autoWakeOnLan
                        StreamingPreferences.save()
                        if (was_off && StreamingPreferences.autoWakeOnLan) {
                            computerModel.wakeAllOfflineHosts()
                        }
                    }
                    visible: model.wakeable
                }
                NavigableMenuItem {
                    text: qsTr("Test Network")
                    onTriggered: {
                        computerModel.testConnectionForComputer(index)
                        testConnectionDialog.open()
                    }
                }

                // §UI-DESKTOP-MODE（2026-12-01，原「點擊直接進入桌面」）：每台主機各自記住（NvComputer::directLaunchDesktop，
                // 依 UUID 存檔）。開著時點這台主機直接串流 Desktop：平面視窗由 PcView.activateHost 推 DesktopLaunchSegue，
                // 完全不經過 App 清單，結束串流回到主機清單；頭盔／VR 介面仍走 AppView 自動開 Desktop（AppModel 的標記）。
                // 要選別的 app 用上面的「檢視所有應用程式」。已配對才有意義；離線時也可以先設好
                NavigableMenuItem {
                    id: desktopModeItem
                    checkable: true
                    // §UI-DESKTOP-DEFAULT：設定裡對所有主機開著時，這一項只顯示狀態、不能單台關掉
                    readonly property bool byDefault: StreamingPreferences.defaultDesktopMode && desktopModeAllowed()
                    enabled: !byDefault
                    checked: byDefault || model.directLaunchDesktop
                    text: byDefault ? qsTr("Desktop mode (on in Settings)") : qsTr("Desktop mode")
                    onTriggered: {
                        var on = !model.directLaunchDesktop
                        console.warn("[VIPLE-UI-DESKTOP] desktop mode " + (on ? "on" : "off") + " host=" + model.name)
                        computerModel.setDirectLaunchDesktop(index, on)
                        // checkable 的項目被點時會自己改 checked、把綁定弄斷；接回模型，之後別處改了也看得到
                        desktopModeItem.checked = Qt.binding(function() { return desktopModeItem.byDefault || model.directLaunchDesktop })
                    }
                    visible: model.paired

                    ToolTip.text: qsTr("Clicking this PC starts streaming its desktop right away, without showing the app list. Use %1 to pick another app.").arg(qsTr("View All Apps"))
                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                }

                NavigableMenuItem {
                    // §HOST-OUTDATED
                    text: qsTr("How to Update the Host")
                    onTriggered: pcGrid.showOutdatedHelp(model.uuid)
                    visible: model.hostOutdated === true
                }

                NavigableMenuItem {
                    text: qsTr("Rename PC")
                    onTriggered: {
                        // §REVIEW-1104：改記主機 UUID，確認時再依 UUID 反查列號，避免對話框開啟期間清單重排改到別台
                        renamePcDialog.pcUuid = model.uuid
                        renamePcDialog.originalName = model.name
                        renamePcDialog.open()
                    }
                }
                NavigableMenuItem {
                    text: qsTr("Delete PC")
                    onTriggered: {
                        // §REVIEW-1104：改記主機 UUID，確認時再依 UUID 反查列號，避免對話框開啟期間清單重排刪到別台
                        deletePcDialog.pcUuid = model.uuid
                        deletePcDialog.pcName = model.name
                        deletePcDialog.open()
                    }
                }
                NavigableMenuItem {
                    text: qsTr("View Details")
                    onTriggered: {
                        showPcDetailsDialog.pcDetails = model.details
                        showPcDetailsDialog.open()
                    }
                }
            }
        }

        // §UI-MENU-1201：長按開選單之後放開，ItemDelegate 仍會送一次 clicked；那一次不能當成「點主機」
        property bool suppressNextClick: false

        onPressed: {
            suppressNextClick = false
        }

        onClicked: {
            if (suppressNextClick) {
                suppressNextClick = false
                console.warn("[VIPLE-UI-MENU] click after long-press ignored host=" + model.name)
                return
            }
            pcGrid.activateHost(model.uuid, "click")
        }

        // §PERF-1113：右鍵選單用到才建（見上方 pcContextMenuLoader），所有開啟點都要走這裡。
        // atCursor：滑鼠／觸控開的出現在游標下；鍵盤／手把開的貼著這一格。via 只用在 log
        function openContextMenu(atCursor, via) {
            pcContextMenuLoader.active = true
            if (!pcContextMenu) {
                return
            }
            pcContextMenu.logTag = "host=" + model.name
            pcContextMenu.openedVia = via
            pcGrid.noteMenuOpened(pcContextMenu, model.uuid)
            if (atCursor && pcContextMenu.popup) {
                // popup() ensures the menu appears under the mouse cursor
                pcContextMenu.popup()
            }
            else {
                // Qt 5.9 doesn't have popup()
                pcContextMenu.open()
            }
        }

        // §UI-MENU-1201：原本用 ItemDelegate 的 pressAndHold，滑鼠左鍵按住超過約 0.8 秒（慢一點的點擊、按著想拖曳、
        // GUI 執行緒忙到按下與放開之間隔太久）也會開出右鍵選單，而且那一下點擊被吞掉。長按開選單只留給觸控；
        // 頭盔 VR 介面的雷射是模擬滑鼠，維持原本可以長按
        QQ.TapHandler {
            acceptedButtons: Qt.LeftButton
            acceptedDevices: VrLauncher.shellActive ? (QQ.PointerDevice.TouchScreen | QQ.PointerDevice.Mouse)
                                                    : QQ.PointerDevice.TouchScreen
            gesturePolicy: QQ.TapHandler.DragThreshold
            onLongPressed: {
                parent.suppressNextClick = true
                parent.openContextMenu(true, VrLauncher.shellActive ? "long-press-shell" : "touch-hold")
            }
        }

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.RightButton;
            onClicked: {
                parent.openContextMenu(true, "right-click")
            }
        }

        Keys.onMenuPressed: {
            // We must use open() here so the menu is positioned on
            // the ItemDelegate and not where the mouse cursor is
            openContextMenu(false, "menu-key")
        }

        Keys.onDeletePressed: {
            // §REVIEW-1104：改記主機 UUID，確認時再依 UUID 反查列號，避免對話框開啟期間清單重排刪到別台
            deletePcDialog.pcUuid = model.uuid
            deletePcDialog.pcName = model.name
            deletePcDialog.open()
        }
    }

    // §UI-MENU-1201／§UI-DESKTOP-MODE：點了狀態未知或離線的主機。能喚醒的先送喚醒封包，等它上線後照常進入
    // （桌面模式就直接開桌面串流）；不能喚醒的說明它離線。等待中可以取消；換頁時自動取消
    NavigableMessageDialog {
        id: hostWaitDialog
        closePolicy: Popup.CloseOnEscape

        property string uuid: ""
        property string hostName: ""
        property bool waiting: false
        property bool woke: false
        property double startMs: 0
        property var returnToApps: null   // §HOST-ASLEEP：見 showHostOffline()
        readonly property int unknownTimeoutMs: 15000
        readonly property int wakeTimeoutMs: 120000

        property bool mismatchShown: false   // §REVIEW-1223 U1：使用者已經看過「身分不同」的說明、自己選了喚醒

        function startWait(hostUuid, st, backToApps, afterMismatchNotice) {
            mismatchShown = afterMismatchNotice === true
            uuid = hostUuid
            returnToApps = backToApps || null
            hostName = st.name
            woke = false
            startMs = Date.now()
            waiting = true
            imageSrc = ""
            showSpinner = true
            standardButtons = Dialog.Cancel
            update(st)
            if (waiting) {
                open()
                waitTimer.start()
            }
        }

        function cancelWait(reason) {
            if (waiting) {
                console.warn("[VIPLE-UI-HOST] wait cancelled host=" + hostName + " reason=" + reason)
            }
            waiting = false
            waitTimer.stop()
            if (visible) {
                close()
            }
        }

        function giveUp(message) {
            console.warn("[VIPLE-UI-HOST] wait gave up host=" + hostName + " woke=" + woke + " ms=" + (Date.now() - startMs))
            waiting = false
            waitTimer.stop()
            showSpinner = false
            imageSrc = "qrc:/res/baseline-error_outline-24px.svg"
            standardButtons = Dialog.Ok
            text = message
            if (!visible) {
                open()
            }
        }

        function update(st) {
            if (!st.found) {
                cancelWait("host-removed")
                return
            }
            var elapsed = Date.now() - startMs
            if (st.online && !st.statusUnknown) {
                console.warn("[VIPLE-UI-HOST] host online after wait host=" + st.name + " woke=" + woke + " ms=" + elapsed)
                waiting = false
                waitTimer.stop()
                if (visible) {
                    close()
                }
                var id = uuid
                var apps = returnToApps
                Qt.callLater(function() {
                    if (apps) {
                        pcGrid.returnToAppList(id, apps)
                    }
                    else {
                        pcGrid.activateHost(id, "after-wait")
                    }
                })
                return
            }
            if (st.statusUnknown) {
                if (elapsed > unknownTimeoutMs) {
                    giveUp(qsTr("Couldn't reach %1.").arg(st.name))
                    return
                }
                text = qsTr("Checking %1's status...").arg(st.name)
                return
            }
            // 離線
            if (!woke) {
                if (st.certMismatch && !mismatchShown) {
                    // §REVIEW-1223 U1：點的時候狀態還沒問到，現在知道是身分不同
                    var mismatchId = uuid
                    var mismatchApps = returnToApps
                    cancelWait("cert-mismatch")
                    Qt.callLater(function() {
                        pcGrid.showHostOffline(mismatchId, mismatchApps, "after-wait")
                    })
                    return
                }
                if (st.wakeable) {
                    woke = true
                    console.warn("[VIPLE-UI-HOST] waking host=" + st.name)
                    computerModel.wakeComputer(st.index)
                }
                else {
                    giveUp(qsTr("%1 is offline. Make sure it is turned on and connected to the network.").arg(st.name))
                    return
                }
            }
            if (elapsed > wakeTimeoutMs) {
                giveUp(qsTr("%1 didn't come online after the wake request.").arg(st.name))
                return
            }
            text = qsTr("Waking %1...").arg(st.name)
        }

        onRejected: {
            if (waiting) {
                cancelWait("user")
            }
        }

        Timer {
            id: waitTimer
            interval: 300
            repeat: true
            onTriggered: {
                if (hostWaitDialog.waiting) {
                    hostWaitDialog.update(computerModel.hostState(hostWaitDialog.uuid))
                }
            }
        }
    }

    // §HOST-ASLEEP：主機離線的說明（見 showHostOffline）。自己放按鈕：NavigableMessageDialog 只有系統的標準按鈕，沒有「喚醒」。
    // 雷射點按鈕、方向鍵與 A 跟 AppView 的 playChoiceDialog 同一套；B／Esc 關閉，點外面不關（雷射很容易點到外面）
    NavigableDialog {
        id: hostOfflineDialog
        closePolicy: Popup.CloseOnEscape
        focus: true

        property string uuid: ""
        property string hostName: ""
        property bool wakeable: false
        property bool certMismatch: false   // §REVIEW-1223 U1：連不上的原因是身分和配對時不同，多「重新配對」與「刪除」
        property var returnToApps: null
        property bool chosen: false

        // §REVIEW-1223 U1：清掉這台釘選的憑證，等下一次輪詢查到「上線、沒有配對」，接著照平常點未配對主機的流程顯示 PIN
        function pairAgain() {
            if (chosen) {
                return
            }
            chosen = true
            var id = uuid
            close()
            Qt.callLater(function() {
                if (computerModel.forgetPairing(id)) {
                    hostWaitDialog.startWait(id, computerModel.hostState(id), null, true)
                }
            })
        }

        function removeHost() {
            if (chosen) {
                return
            }
            chosen = true
            var id = uuid
            var name = hostName
            close()
            Qt.callLater(function() {
                deletePcDialog.pcUuid = id
                deletePcDialog.pcName = name
                deletePcDialog.open()
            })
        }

        function wake() {
            // Return 與 Button 的預設啟動可能各送一次 clicked，只收第一次
            if (chosen) {
                return
            }
            chosen = true
            var id = uuid
            var apps = returnToApps
            close()
            Qt.callLater(function() {
                var st = computerModel.hostState(id)
                if (st.found) {
                    // 這段時間主機已經自己上線的話，startWait 會馬上繼續、不送喚醒封包
                    hostWaitDialog.startWait(id, st, apps, certMismatch)
                }
            })
        }

        onOpened: {
            chosen = false
            // 身分不同時焦點放「關閉」：重新配對與刪除都不當預設值，要使用者自己選
            var button = wakeable && !certMismatch ? offlineWakeButton : offlineCloseButton
            // 上次關閉時就有焦點的話，forceActiveFocus() 不會重畫焦點框。先放掉再給
            button.focus = false
            button.forceActiveFocus(Qt.TabFocus)
        }

        ColumnLayout {
            spacing: 12

            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                textFormat: Text.PlainText   // 主機名稱來自網路
                text: hostOfflineDialog.certMismatch
                      ? qsTr("%1 answered with a different identity than the one you paired with. If you reinstalled it or reset its settings, pair with it again. If not, another device may be pretending to be it.").arg(hostOfflineDialog.hostName)
                      : hostOfflineDialog.wakeable
                      ? qsTr("%1 is offline. It may have gone to sleep.").arg(hostOfflineDialog.hostName)
                      : qsTr("%1 is offline. Make sure it is turned on and connected to the network.").arg(hostOfflineDialog.hostName)
            }

            // KeyNavigation 會跳過看不見的按鈕，四顆照順序串起來就好
            Button {
                id: offlinePairButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                Layout.minimumWidth: 320
                visible: hostOfflineDialog.certMismatch
                focusPolicy: Qt.TabFocus
                text: qsTr("Pair Again")
                KeyNavigation.down: offlineDeleteButton
                KeyNavigation.right: offlineDeleteButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: hostOfflineDialog.pairAgain()
            }

            Button {
                id: offlineDeleteButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                Layout.minimumWidth: 320
                visible: hostOfflineDialog.certMismatch
                focusPolicy: Qt.TabFocus
                text: qsTr("Delete PC")
                KeyNavigation.up: offlinePairButton
                KeyNavigation.left: offlinePairButton
                KeyNavigation.down: offlineWakeButton
                KeyNavigation.right: offlineWakeButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: hostOfflineDialog.removeHost()
            }

            Button {
                id: offlineWakeButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                Layout.minimumWidth: 320
                visible: hostOfflineDialog.wakeable
                focusPolicy: Qt.TabFocus
                text: qsTr("Wake PC")
                KeyNavigation.up: offlineDeleteButton
                KeyNavigation.left: offlineDeleteButton
                KeyNavigation.down: offlineCloseButton
                KeyNavigation.right: offlineCloseButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: hostOfflineDialog.wake()
            }

            Button {
                id: offlineCloseButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                Layout.minimumWidth: 320
                focusPolicy: Qt.TabFocus
                flat: hostOfflineDialog.wakeable || hostOfflineDialog.certMismatch
                text: qsTr("Close")
                KeyNavigation.up: offlineWakeButton
                KeyNavigation.left: offlineWakeButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: hostOfflineDialog.close()
            }
        }
    }

    ErrorMessageDialog {
        id: errorDialog

        // Using Setup-Guide here instead of Troubleshooting because it's likely that users
        // will arrive here by forgetting to enable GameStream or not forwarding ports.
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide"
    }

    // VipleStream editorial pairing dialog — big PIN digits in
    // sharp-edged boxes, monospace meta, "waiting" pulse. Replaces
    // the text-only NavigableMessageDialog layout.  External API
    // preserved: set `pairDialog.pin` then `pairDialog.open()`,
    // and PcView.pairingComplete() still calls close().
    NavigableDialog {
        id: pairDialog
        closePolicy: Popup.CloseOnEscape

        property string pin : "0000"
        property bool pairingCancelled : false
        property bool closingAfterComplete : false
        property int pairToken : 0  // §REVIEW-1213 U401#1
        standardButtons: Dialog.Cancel

        onRejected: {
            // §REVIEW-1104：Cancel／Esc 只標記取消，晚到的結果不要開錯誤對話框；已送出的 pair 請求不在這裡中止
            if (!closingAfterComplete) {
                pairingCancelled = true
            }
        }

        // Transparent surround; the content Column provides its own ink2 panel.
        background: Rectangle {
            color: "#14170F"           // vs ink2
            border.color: "#2D3127"    // vs line2
            border.width: 1
            radius: 0
        }

        ColumnLayout {
            spacing: 16

            // Editorial meta header
            RowLayout {
                spacing: 8
                Rectangle { width: 8; height: 8; radius: 1; color: "#D4FF3A" }
                Label {
                    text: "§ 02 · " + qsTr("PAIRING") + "  ·  " + qsTr("STEP 02 / 03")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.6
                    color: "#D4FF3A"
                }
            }

            Label {
                text: qsTr("Enter PIN on host")
                font.pointSize: 24
                font.bold: true
                font.letterSpacing: -0.8
                color: "#F2F5E1"
            }

            // PIN digit boxes — each digit in its own sharp-edged cell
            Row {
                Layout.alignment: Qt.AlignHCenter
                spacing: 10

                Repeater {
                    // Repeat one cell per character in pin (always 4 for real pairing,
                    // but guard against empty / placeholder strings).
                    model: pairDialog.pin.length > 0 ? pairDialog.pin.length : 4

                    delegate: Rectangle {
                        width: 62
                        height: 90
                        color: index === 1 ? "#1B2000" : "transparent"   // subtle tint on one cell
                        border.color: "#2D3127"
                        border.width: 1
                        radius: 0

                        Label {
                            anchors.centerIn: parent
                            text: pairDialog.pin.length > index ? pairDialog.pin.charAt(index) : "—"
                            font.pointSize: 36
                            font.bold: true
                            font.letterSpacing: -1.5
                            color: "#F2F5E1"
                        }
                    }
                }
            }

            // Host helper + VipleStream-Server fallback copy
            Label {
                Layout.maximumWidth: 420
                text: qsTr("If your host PC is running VipleStream-Server, navigate to the VipleStream-Server web UI to enter the PIN.")
                font.pointSize: 10
                color: "#8B8E7E"           // vs mute
                wrapMode: Text.Wrap
            }

            // Waiting pulse
            RowLayout {
                spacing: 6
                Rectangle {
                    id: pairWaitPip
                    width: 6; height: 6; radius: 1
                    color: "#D4FF3A"
                    SequentialAnimation on opacity {
                        // §PERF-1113：對話框關著時不跑（同上方橫幅的小方塊）
                        // §REVIEW-1215 R051：頭盔殼層中也不跑，避免持續重畫讀回
                        running: pairWaitPip.visible && !VrLauncher.shellActive
                        loops: Animation.Infinite
                        NumberAnimation { from: 1.0; to: 0.35; duration: 800 }
                        NumberAnimation { from: 0.35; to: 1.0; duration: 800 }
                    }
                }
                Label {
                    text: qsTr("WAITING FOR HOST")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.4
                    color: "#8B8E7E"
                }
            }
        }
    }

    NavigableMessageDialog {
        id: deletePcDialog
        // don't allow edits to the rest of the window while open
        // §REVIEW-1104：以 UUID 記錄目標主機，確認時依 UUID 找列，找不到即取消
        property string pcUuid : ""
        property string pcName : ""
        text: qsTr("Are you sure you want to remove '%1'?").arg(pcName)
        standardButtons: Dialog.Yes | Dialog.No

        onAccepted: {
            var idx = computerModel.indexForUuid(pcUuid)
            if (idx >= 0) {
                computerModel.deleteComputer(idx)
            }
        }
    }

    NavigableMessageDialog {
        id: testConnectionDialog
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.Ok

        onAboutToShow: {
            testConnectionDialog.text = qsTr("VipleStream is testing your network connection to determine if any required ports are blocked.") + "\n\n" + qsTr("This may take a few seconds…")
            showSpinner = true
        }

        function connectionTestComplete(result, blockedPorts)
        {
            if (result === -1) {
                text = qsTr("The network test could not be performed because none of VipleStream's connection testing servers were reachable from this PC. Check your Internet connection or try again later.")
                imageSrc = "qrc:/res/baseline-warning-24px.svg"
            }
            else if (result === 0) {
                text = qsTr("This network does not appear to be blocking VipleStream. If you still have trouble connecting, check your PC's firewall settings.") + "\n\n" + qsTr("If you are trying to stream over the Internet, install the VipleStream-Server Internet Hosting Tool on your gaming PC and run the included Internet Streaming Tester to check your gaming PC's Internet connection.")
                imageSrc = "qrc:/res/baseline-check_circle_outline-24px.svg"
            }
            else {
                text = qsTr("Your PC's current network connection seems to be blocking VipleStream. Streaming over the Internet may not work while connected to this network.") + "\n\n" + qsTr("The following network ports were blocked:") + "\n"
                text += blockedPorts
                imageSrc = "qrc:/res/baseline-error_outline-24px.svg"
            }

            // Stop showing the spinner and show the image instead
            showSpinner = false
        }
    }

    NavigableDialog {
        id: renamePcDialog
        property string label: qsTr("Enter the new name for this PC:")
        property string originalName
        // §REVIEW-1104：以 UUID 記錄目標主機，確認時依 UUID 找列，找不到即取消
        property string pcUuid : "";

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
                var idx = computerModel.indexForUuid(pcUuid)
                if (idx >= 0) {
                    computerModel.renameComputer(idx, editText.text)
                }
            }
        }

        ColumnLayout {
            Label {
                text: renamePcDialog.label
                font.bold: true
            }

            TextField {
                id: editText
                placeholderText: HostText.plain(renamePcDialog.originalName)   // §REVIEW-1224 S3-7：提示文字沒有 textFormat 可設
                Layout.fillWidth: true
                focus: true

                Keys.onReturnPressed: {
                    renamePcDialog.accept()
                }

                Keys.onEnterPressed: {
                    renamePcDialog.accept()
                }
            }
        }
    }

    // §HOST-OUTDATED：怎麼更新主機（見 showOutdatedHelp）
    NavigableMessageDialog {
        id: hostOutdatedDialog
        imageSrc: "qrc:/res/baseline-help_outline-24px.svg"
        standardButtons: Dialog.Ok
    }

    NavigableMessageDialog {
        id: showPcDetailsDialog
        property string pcDetails : "";
        text: showPcDetailsDialog.pcDetails
        imageSrc: "qrc:/res/baseline-help_outline-24px.svg"
        standardButtons: Dialog.Ok
    }

    ScrollBar.vertical: ScrollBar {}
}
