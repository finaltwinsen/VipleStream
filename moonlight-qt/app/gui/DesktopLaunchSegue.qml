import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3

import AppModel 1.0
import ComputerManager 1.0

import "HostText.js" as HostText

// §UI-DESKTOP-MODE（2026-12-01）：主機開了「桌面模式」時，點主機卡片推的是這一頁，不是 App 清單（AppView）。
// 這一頁只是連線畫面：在背景用一份不顯示的 AppModel 找到名為 Desktop 的 app（主機還沒有快取清單時等輪詢抓回來），
// 處理「主機上已經有別的 app 在跑」「被別台裝置佔用」，然後用 replace 把自己換成 StreamSegue。
// 串流結束時 StreamSegue pop 掉自己，底下就是主機清單——整個過程導覽堆疊裡從來沒有 App 清單。
// 找不到 Desktop 時才換成 App 清單（並提示）。
Item {
    id: segue

    property int computerIndex: -1      // ComputerManager 的序號（AppModel 用；只用來在沒有 hostStateFn 時備援）
    property string hostUuid: ""
    property string hostName: ""
    // §REVIEW-1215 R051：PcView 給的查詢函式；延後使用主機時一律用 hostUuid 重查 managerIndex，不保存舊列號
    property var hostStateFn: null
    property var showError: null        // PcView 給的：在主機清單上顯示錯誤（這一頁會被拿掉，對話框不能放在這裡）
    // PcView 給的：在 PcView 的 context 建下一頁。不能用這一頁的 Qt.createComponent——這一頁換掉後會被銷毀，
    // 在這裡建的頁面 context 跟著失效（StreamSegue 的 Loader 會「Object or context destroyed during incubation」，串流不會開始）
    property var pageFactory: null
    // §HOST-ASLEEP：PcView 給的：在主機清單上說明這台主機離線並問要不要喚醒；沒給就用 showError
    property var showOffline: null
    property var pendingAction: null    // 等主機回應之後要做的事（開串流、結束舊 app）
    property int hostCheckToken: 0
    property var showToast: null        // PcView 給的：在別頁上顯示提示（理由同上）

    property AppModel appModel: null
    property bool started: false
    property bool finished: false       // 已經交棒（串流／結束舊 app／App 清單）或取消
    property bool keepAlive: false      // 交給 QuitSegue 時它還要用 appModel 結束舊 app，這一頁不能銷毀
    property double startMs: 0
    property string stageText: qsTr("Connecting to %1...").arg(hostName)

    readonly property int appListTimeoutMs: 20000

    // §REVIEW-1215 R051：ComputerManager::getComputers() 會依 mDNS 發現增刪重排，當下依 hostUuid 反查最新序號
    function resolveManagerIndex() {
        if (hostStateFn) {
            var st = hostStateFn(hostUuid)
            if (!st || !st.found) {
                return -1
            }
            return st.managerIndex
        }
        return computerIndex
    }

    objectName: hostName

    function log(msg) {
        console.warn("[VIPLE-UI-DESKTOP] " + msg + " host=" + hostName + " ms=" + Math.round(Date.now() - startMs))
    }

    // §UI-MENU-1201：雙擊主機卡片時第二下會落在這一頁（取消鈕、對話框的按鈕可能剛好在游標下）。
    // 建立後一個系統雙擊間隔內的點擊不算
    property double createdMs: Date.now()

    // 對話框（接管、已經有 app 在跑）等雙擊間隔過了才開，第二下點擊才不會剛好按到「是」
    property var pendingDialog: null
    function openDialog(dialog) {
        var wait = Qt.styleHints.mouseDoubleClickInterval - (Date.now() - createdMs)
        if (wait <= 0) {
            dialog.open()
            return
        }
        pendingDialog = dialog
        dialogDelay.interval = wait + 50
        dialogDelay.start()
    }
    Timer {
        id: dialogDelay
        onTriggered: {
            if (segue.pendingDialog) {
                segue.pendingDialog.open()
                segue.pendingDialog = null
            }
        }
    }

    function tooSoon(what) {
        var dt = Date.now() - createdMs
        if (dt < Qt.styleHints.mouseDoubleClickInterval) {
            log("click ignored " + what + " " + Math.round(dt) + " ms after the host was clicked (double-click)")
            return true
        }
        return false
    }

    StackView.onActivated: {
        // 跟其他過場頁一樣把工具列藏起來（StreamSegue 也會藏、離開時再打開）
        toolBar.visible = false
        if (started) {
            return
        }
        started = true
        startMs = Date.now()
        // §REVIEW-1215 R051：初始化 AppModel 前依 hostUuid 重查最新 managerIndex
        var managerIndex = resolveManagerIndex()
        if (managerIndex < 0) {
            finished = true
            log("host no longer in the list")
            Qt.callLater(function() { fail(qsTr("%1 is no longer in the host list.").arg(hostName)) })
            return
        }
        appModel = Qt.createQmlObject('import AppModel 1.0; AppModel {}', segue, '')
        // showHiddenGames=true：使用者把 Desktop 藏起來了也照樣找得到
        appModel.initialize(ComputerManager, managerIndex, true)
        appModel.computerLost.connect(onComputerLost)
        appModel.hostCheckFinished.connect(onHostCheckFinished)
        log("start apps=" + appModel.appCount())
        pollTimer.start()
        // 不要在 onActivated 裡直接 replace（StackView 還在完成這次 push）
        Qt.callLater(tryLaunch)
    }

    StackView.onDeactivating: {
        toolBar.visible = true
        // 離開的轉場動畫（約 200 ms）期間「主機有回應」的結果還是會到：先清掉，不然已經取消了還會開串流、把主機清單換掉
        pendingAction = null
        hostCheckToken = 0
    }

    StackView.onRemoved: {
        pollTimer.stop()
        dialogDelay.stop()
        pendingDialog = null
        if (!finished) {
            // 使用者按 Esc／返回
            finished = true
            log("cancelled (left the page)")
        }
        pendingAction = null
        if (appModel) {
            appModel.computerLost.disconnect(onComputerLost)
            appModel.hostCheckFinished.disconnect(onHostCheckFinished)
        }
        if (!keepAlive) {
            Qt.callLater(function() { segue.destroy() })
        }
    }

    function onComputerLost(offline) {
        if (finished) {
            return
        }
        finished = true
        pollTimer.stop()
        log("host lost while connecting offline=" + offline)
        if (offline) {
            goOffline()
        }
        else {
            // §HOST-ASLEEP：解除配對原本也說成離線
            fail(qsTr("%1 is no longer paired with this device.").arg(hostName))
        }
    }

    // §HOST-ASLEEP：回到主機清單，由它說明並問要不要喚醒
    function goOffline() {
        if (!showOffline) {
            fail(qsTr("%1 went offline.").arg(hostName))
            return
        }
        var sink = showOffline
        var uuid = hostUuid
        stackView.pop()
        sink(uuid)
    }

    // §HOST-ASLEEP：開串流（或先結束舊 app）之前確認主機有回應，理由見 AppView.launchWhenHostAwake
    function whenHostAwake(fn) {
        var token = appModel.checkHostResponding()
        if (token === 0) {
            fn()
            return
        }
        if (stageText === "") {
            stageText = qsTr("Connecting to %1...").arg(hostName)
        }
        pendingAction = fn
        hostCheckToken = token
    }

    function onHostCheckFinished(token, responding) {
        if (token !== hostCheckToken || !pendingAction) {
            return   // 已經離開這一頁
        }
        var fn = pendingAction
        pendingAction = null
        if (responding) {
            fn()
            return
        }
        log("host did not answer before launch")
        goOffline()
    }

    function fail(text) {
        var sink = showError
        stackView.pop()
        if (sink) {
            sink(text)
        }
    }

    function cancel() {
        if (finished || tooSoon("cancel")) {
            return
        }
        finished = true
        pollTimer.stop()
        log("cancelled (button)")
        stackView.pop()
    }

    function tryLaunch() {
        if (finished || !appModel) {
            return
        }
        var idx = appModel.desktopAppIndex()
        if (idx < 0) {
            var n = appModel.appCount()
            if (n > 0) {
                fallbackToAppList()
                return
            }
            if (Date.now() - startMs > appListTimeoutMs) {
                finished = true
                pollTimer.stop()
                log("app list timeout")
                fail(qsTr("Couldn't load the app list from %1.").arg(hostName))
                return
            }
            stageText = qsTr("Loading app list...")
            return
        }

        finished = true
        pollTimer.stop()
        decide(idx)
    }

    function decide(idx) {
        var runningId = appModel.getRunningAppId()
        var runningIdx = appModel.indexForAppId(runningId)
        log("desktop found index=" + idx + " runningId=" + runningId + " runningIsDesktop=" + (runningIdx === idx))

        if (runningId !== 0) {
            // §M.2：被別台裝置佔用時先問要不要接管（同 AppView 的判斷）
            var ownerUuid = appModel.getSessionOwnerUuid()
            if (ownerUuid !== "" && ownerUuid !== appModel.getLocalUniqueId() && !appModel.isSessionOwnedByCaller()) {
                takeoverDialog.ownerName = appModel.getSessionOwnerName() || ownerUuid
                stageText = ""
                openDialog(takeoverDialog)
                return
            }
            if (runningIdx !== idx) {
                // §REVIEW-1215 R051：保存穩定的 runningId，不保存列號；對話框確認時再反查
                runningAppDialog.runningId = runningId
                runningAppDialog.runningInList = runningIdx >= 0
                runningAppDialog.runningName = appModel.getRunningAppName() || qsTr("another app")
                stageText = ""
                openDialog(runningAppDialog)
                return
            }
        }

        startStream(idx, runningId !== 0 && runningIdx === idx, false)
    }

    function startStream(idx, isResume, takeover) {
        // 等待期間清單可能重排：記 app id，回來再反查列號
        var appId = appModel.appIdAt(idx)
        whenHostAwake(function() {
            startStreamNow(appModel.indexForAppId(appId), isResume, takeover)
        })
    }

    function startStreamNow(idx, isResume, takeover) {
        if (idx < 0 || idx >= appModel.appCount()) {
            log("launch aborted: app no longer in list")
            fail(qsTr("That app is no longer available on %1.").arg(hostName))
            return
        }
        var name = appModel.nameAt(idx)
        log("stream app=" + name + " resume=" + isResume + " takeover=" + takeover)
        var s = pageFactory("StreamSegue.qml", {
                                           "appName": name,
                                           "session": appModel.createSessionForApp(idx, takeover),
                                           "isResume": isResume
                                       })
        stackView.replace(segue, s, StackView.Immediate)
    }

    function quitThenStream(runningName) {
        whenHostAwake(function() { quitThenStreamNow(runningName) })
    }

    function quitThenStreamNow(runningName) {
        // §REVIEW-1215 R051：當下重找 Desktop 的列號，不沿用對話框開啟時的 desktopIndex
        var idx = appModel.desktopAppIndex()
        if (idx < 0 || idx >= appModel.appCount()) {
            log("quit then stream aborted: Desktop no longer in list")
            fail(qsTr("Desktop is no longer available on %1.").arg(hostName))
            return
        }
        log("quit running app=" + runningName + " then stream Desktop")
        keepAlive = true
        var model = appModel
        var q = pageFactory("QuitSegue.qml", {
                                           "appName": runningName,
                                           "quitRunningAppFn": function() { model.quitRunningApp() },
                                           "nextAppName": model.nameAt(idx),
                                           "nextSession": model.createSessionForApp(idx),
                                           // §REVIEW-1203：QuitSegue 離開 StackView 後才銷毀這一頁（連同 appModel），不然 keepAlive 讓它一直留著
                                           "cleanupFn": function() { segue.destroy() }
                                       })
        stackView.replace(segue, q, StackView.Immediate)
    }

    function fallbackToAppList() {
        // §REVIEW-1215 R051：等待期間主機清單可能重排，建立 AppView 前依 hostUuid 重查最新 managerIndex，
        // 並帶上最初的點擊時間讓 AppView 沿用雙擊防護
        var managerIndex = resolveManagerIndex()
        if (managerIndex < 0) {
            finished = true
            pollTimer.stop()
            log("host no longer in the list")
            fail(qsTr("%1 is no longer in the host list.").arg(hostName))
            return
        }
        finished = true
        pollTimer.stop()
        log("no Desktop app: showing the app list")
        // showGames=true：這次不再自動啟動直接啟動的 app（使用者是要挑一個）
        var appView = pageFactory("AppView.qml", {"computerIndex": managerIndex,
                                                  "objectName": hostName,
                                                  "showGames": true,
                                                  "hostClickMs": createdMs})
        stackView.replace(segue, appView, StackView.Immediate)

        if (showToast) {
            showToast(appView, qsTr("%1 doesn't have an app named Desktop, so the app list is shown instead.").arg(hostName))
        }
    }

    Timer {
        id: pollTimer
        interval: 250
        repeat: true
        onTriggered: segue.tryLaunch()
    }

    ColumnLayout {
        anchors.centerIn: parent
        spacing: 24

        Row {
            Layout.alignment: Qt.AlignHCenter
            spacing: 5
            visible: segue.stageText !== ""

            BusyIndicator {
                id: stageSpinner
                running: visible
            }

            Label {
                height: stageSpinner.height
                text: segue.stageText
                textFormat: Text.PlainText   // 主機名稱來自網路
                font.pointSize: 20
                verticalAlignment: Text.AlignVCenter
                wrapMode: Text.Wrap
            }
        }

        Button {
            id: cancelButton
            Layout.alignment: Qt.AlignHCenter
            visible: !segue.finished
            text: qsTr("Cancel")
            focus: true
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: segue.cancel()
        }
    }

    // §M.2：這台主機的工作階段被別台裝置佔用
    NavigableMessageDialog {
        id: takeoverDialog
        property string ownerName: ""
        text: qsTr("%1 is currently using this host. Do you want to take over the session? Their session will be disconnected.").arg(ownerName)
        standardButtons: Dialog.Yes | Dialog.No

        // 「否」、Esc、點外面都會送 rejected（Dialog 的 closeOrReject）
        onAccepted: {
            // §REVIEW-1215 R051：當下重找 Desktop 的列號，不沿用對話框開啟時的 desktopIndex
            Qt.callLater(function() {
                var idx = appModel.desktopAppIndex()
                if (idx < 0) {
                    segue.log("desktop app disappeared before takeover")
                    segue.fail(qsTr("Desktop is no longer available on %1.").arg(hostName))
                    return
                }
                segue.startStream(idx, false, true)
            })
        }
        onRejected: {
            segue.log("takeover declined")
            Qt.callLater(function() { stackView.pop() })
        }
    }

    // 主機上已經有別的 app 在跑：繼續那個、結束它再開桌面、或取消。不顯示 App 清單
    NavigableDialog {
        id: runningAppDialog
        closePolicy: Popup.CloseOnEscape
        title: qsTr("%1 is already running on %2").arg(runningName).arg(segue.hostName)
        // §REVIEW-1213 M8：標題含主機給的 app 名稱與主機名稱。Dialog 預設的標題是 AutoText，改成自己的純文字標題
        header: Label {
            text: runningAppDialog.title
            visible: text.length > 0
            textFormat: Text.PlainText
            elide: Label.ElideRight
            font.bold: true
            font.pointSize: 14
            padding: 24
            bottomPadding: 0
        }

        // §REVIEW-1215 R051：以 runningId／runningInList 取代列號；Desktop 確認時再查 desktopAppIndex()
        property int runningId: 0
        property bool runningInList: false
        property string runningName: ""
        property string choice: ""

        function choose(c) {
            if (choice !== "" || segue.tooSoon("dialog:" + (c === "" ? "cancel" : c))) {
                return
            }
            choice = c
            close()
        }

        onOpened: {
            choice = ""
            resumeButton.focus = false
            if (resumeButton.enabled) {
                resumeButton.forceActiveFocus(Qt.TabFocus)
            }
            else {
                quitButton.forceActiveFocus(Qt.TabFocus)
            }
        }

        onClosed: {
            var c = choice
            segue.log("running app dialog choice=" + (c === "" ? "cancel" : c) + " running=" + runningName)
            if (c === "resume") {
                Qt.callLater(function() {
                    var idx = appModel.indexForAppId(runningAppDialog.runningId)
                    if (idx < 0) {
                        segue.log("running app no longer in list id=" + runningAppDialog.runningId)
                        segue.fail(qsTr("%1 is no longer in the app list.").arg(runningAppDialog.runningName))
                        return
                    }
                    segue.startStream(idx, true, false)
                })
            }
            else if (c === "quit") {
                Qt.callLater(function() { segue.quitThenStream(runningAppDialog.runningName) })
            }
            else {
                Qt.callLater(function() { stackView.pop() })
            }
        }

        ColumnLayout {
            spacing: 12

            Button {
                id: resumeButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                // 正在跑的 app 不在清單裡（例如 host 端自己開的 VR 程式）時不能接回
                enabled: runningAppDialog.runningInList
                // §REVIEW-1224 S3-6：這顆與下面 Quit 的文字含主機給的 app 名稱。Material Button 沒有 textFormat，
                // 自訂 contentItem 在深色主題下文字顏色會錯（§REVIEW-1215 SV-R051），所以改成先把名稱處理成純文字
                text: qsTr("Resume %1").arg(HostText.plain(runningAppDialog.runningName))
                KeyNavigation.down: quitButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: runningAppDialog.choose("resume")
            }

            Button {
                id: quitButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                text: qsTr("Quit %1 and stream the desktop").arg(HostText.plain(runningAppDialog.runningName))
                KeyNavigation.up: resumeButton
                KeyNavigation.down: cancelChoiceButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: runningAppDialog.choose("quit")
            }

            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                text: qsTr("Any unsaved progress in %1 will be lost.").arg(runningAppDialog.runningName)
                textFormat: Text.PlainText
                font.pointSize: 10
                opacity: 0.8
            }

            Button {
                id: cancelChoiceButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                flat: true
                text: qsTr("Cancel")
                KeyNavigation.up: quitButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: runningAppDialog.choose("")
            }
        }
    }
}
