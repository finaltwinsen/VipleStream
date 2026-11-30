import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3

import AppModel 1.0
import ComputerManager 1.0

// §UI-DESKTOP-MODE（2026-12-01）：主機開了「桌面模式」時，點主機卡片推的是這一頁，不是 App 清單（AppView）。
// 這一頁只是連線畫面：在背景用一份不顯示的 AppModel 找到名為 Desktop 的 app（主機還沒有快取清單時等輪詢抓回來），
// 處理「主機上已經有別的 app 在跑」「被別台裝置佔用」，然後用 replace 把自己換成 StreamSegue。
// 串流結束時 StreamSegue pop 掉自己，底下就是主機清單——整個過程導覽堆疊裡從來沒有 App 清單。
// 找不到 Desktop 時才換成 App 清單（並提示）。
Item {
    id: segue

    property int computerIndex: -1      // ComputerManager 的序號（AppModel 用）
    property string hostUuid: ""
    property string hostName: ""
    property var showError: null        // PcView 給的：在主機清單上顯示錯誤（這一頁會被拿掉，對話框不能放在這裡）

    property AppModel appModel: null
    property bool started: false
    property bool finished: false       // 已經交棒（串流／結束舊 app／App 清單）或取消
    property bool keepAlive: false      // 交給 QuitSegue 時它還要用 appModel 結束舊 app，這一頁不能銷毀
    property double startMs: 0
    property string stageText: qsTr("Connecting to %1...").arg(hostName)

    readonly property int appListTimeoutMs: 20000

    objectName: hostName

    function log(msg) {
        console.warn("[VIPLE-UI-DESKTOP] " + msg + " host=" + hostName + " ms=" + Math.round(Date.now() - startMs))
    }

    StackView.onActivated: {
        // 跟其他過場頁一樣把工具列藏起來（StreamSegue 也會藏、離開時再打開）
        toolBar.visible = false
        if (started) {
            return
        }
        started = true
        startMs = Date.now()
        appModel = Qt.createQmlObject('import AppModel 1.0; AppModel {}', segue, '')
        // showHiddenGames=true：使用者把 Desktop 藏起來了也照樣找得到
        appModel.initialize(ComputerManager, computerIndex, true)
        appModel.computerLost.connect(onComputerLost)
        log("start apps=" + appModel.appCount())
        pollTimer.start()
        // 不要在 onActivated 裡直接 replace（StackView 還在完成這次 push）
        Qt.callLater(tryLaunch)
    }

    StackView.onDeactivating: {
        toolBar.visible = true
    }

    StackView.onRemoved: {
        pollTimer.stop()
        if (!finished) {
            // 使用者按 Esc／返回
            finished = true
            log("cancelled (left the page)")
        }
        if (appModel) {
            appModel.computerLost.disconnect(onComputerLost)
        }
        if (!keepAlive) {
            Qt.callLater(function() { segue.destroy() })
        }
    }

    function onComputerLost() {
        if (finished) {
            return
        }
        finished = true
        pollTimer.stop()
        log("host lost while connecting")
        fail(qsTr("%1 went offline.").arg(hostName))
    }

    function fail(text) {
        var sink = showError
        stackView.pop()
        if (sink) {
            sink(text)
        }
    }

    function cancel() {
        if (finished) {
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
                takeoverDialog.desktopIndex = idx
                stageText = ""
                takeoverDialog.open()
                return
            }
            if (runningIdx !== idx) {
                runningAppDialog.desktopIndex = idx
                runningAppDialog.runningIndex = runningIdx
                runningAppDialog.runningName = appModel.getRunningAppName() || qsTr("another app")
                stageText = ""
                runningAppDialog.open()
                return
            }
        }

        startStream(idx, runningId !== 0 && runningIdx === idx, false)
    }

    function startStream(idx, isResume, takeover) {
        var name = appModel.nameAt(idx)
        log("stream app=" + name + " resume=" + isResume + " takeover=" + takeover)
        var component = Qt.createComponent("StreamSegue.qml")
        var s = component.createObject(stackView, {
                                           "appName": name,
                                           "session": appModel.createSessionForApp(idx, takeover),
                                           "isResume": isResume
                                       })
        stackView.replace(segue, s, StackView.Immediate)
    }

    function quitThenStream(idx, runningName) {
        log("quit running app=" + runningName + " then stream Desktop")
        keepAlive = true
        var model = appModel
        var component = Qt.createComponent("QuitSegue.qml")
        var q = component.createObject(stackView, {
                                           "appName": runningName,
                                           "quitRunningAppFn": function() { model.quitRunningApp() },
                                           "nextAppName": model.nameAt(idx),
                                           "nextSession": model.createSessionForApp(idx)
                                       })
        stackView.replace(segue, q, StackView.Immediate)
    }

    function fallbackToAppList() {
        finished = true
        pollTimer.stop()
        log("no Desktop app: showing the app list")
        var component = Qt.createComponent("AppView.qml")
        // showGames=true：這次不再自動啟動直接啟動的 app（使用者是要挑一個）
        var appView = component.createObject(stackView, {"computerIndex": computerIndex, "objectName": hostName, "showGames": true})
        stackView.replace(segue, appView, StackView.Immediate)

        var toast = Qt.createQmlObject('import QtQuick.Controls 2.2; ToolTip {}', appView, '')
        toast.timeout = 6000
        toast.text = qsTr("%1 doesn't have an app named Desktop, so the app list is shown instead.").arg(hostName)
        if (toast.contentItem) {
            toast.contentItem.textFormat = Text.PlainText
        }
        toast.visible = true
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
        property int desktopIndex: -1
        text: qsTr("%1 is currently using this host. Do you want to take over the session? Their session will be disconnected.").arg(ownerName)
        standardButtons: Dialog.Yes | Dialog.No

        // 「否」、Esc、點外面都會送 rejected（Dialog 的 closeOrReject）
        onAccepted: {
            var idx = desktopIndex
            Qt.callLater(function() { segue.startStream(idx, false, true) })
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

        property int desktopIndex: -1
        property int runningIndex: -1
        property string runningName: ""
        property string choice: ""

        function choose(c) {
            if (choice !== "") {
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
                Qt.callLater(function() { segue.startStream(runningAppDialog.runningIndex, true, false) })
            }
            else if (c === "quit") {
                Qt.callLater(function() { segue.quitThenStream(runningAppDialog.desktopIndex, runningAppDialog.runningName) })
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
                enabled: runningAppDialog.runningIndex >= 0
                text: qsTr("Resume %1").arg(runningAppDialog.runningName)
                KeyNavigation.down: quitButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: runningAppDialog.choose("resume")
            }

            Button {
                id: quitButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                text: qsTr("Quit %1 and stream the desktop").arg(runningAppDialog.runningName)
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
