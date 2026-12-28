import QtQuick 2.9
// §UI-MENU-1201：TapHandler／PointerDevice 是 2.12 起才有；用限定名稱匯入，這一頁其他型別的版本不變
import QtQuick 2.15 as QQ
import QtQuick.Controls 2.2
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

import AppModel 1.0
import ComputerManager 1.0
import SdlGamepadKeyNavigation 1.0
import StreamingPreferences 1.0
import VrLauncher 1.0

import "HostText.js" as HostText

CenteredGridView {
    property int computerIndex
    property AppModel appModel : createModel()
    property bool activated
    property bool showHiddenGames
    property bool showGames
    // §REVIEW-1215 R051：model 變動時遞增，讓用 Q_INVOKABLE 算出來的橫幅文字／狀態跟着更新
    property int bannerRevision: 0

    // Bold variant sizes the library tiles up to cover-story proportions
    // so each box-art reads like a zine poster; Safe keeps the packed
    // 8-column reading grid from §03 Safe GameGrid.
    readonly property bool bold: StreamingPreferences.designVariant == StreamingPreferences.DV_BOLD

    id: appGrid
    focus: true
    activeFocusOnTab: true
    // VipleStream H.4 v1.2.108: leave room at the top for the pinned
    // Steam profile bar (52px) when it's visible.  Without this the
    // first row of app tiles renders directly under the bar.
    // 過濾列出現時一樣算進來（放在帳號列下方）
    topMargin: 20 + (pinnedSteamBar.visible ? 52 : 0) + (appFilterBar.visible ? appFilterBar.height : 0)
    // 固定在上方的列會蓋住捲到頂的那一排：用鍵盤或手把往上走時，讓選到的格子停在它們下面
    highlightRangeMode: topMargin > 20 ? GridView.ApplyRange : GridView.NoHighlightRange
    preferredHighlightBegin: topMargin
    marginItemCount: appFilterBar.visible && appModel ? Math.max(count, appModel.totalCount) : count
    preferredHighlightEnd: height
    // 帳號列是查到帳號之後才出現；還停在最上面時跟著往下移，不然橫幅標題會被它蓋住
    onTopMarginChanged: Qt.callLater(function() {
        if (!appGrid.moving && appGrid.contentY <= appGrid.originY + 1)
            appGrid.contentY = appGrid.originY - appGrid.topMargin
    })
    bottomMargin: 5
    cellWidth: bold ? 310 : 230
    cellHeight: bold ? 410 : 297

    // VipleStream H.4: while a Steam-account-switch is in flight (server
    // shutting down + relogging Steam, ~10–30 s), suppress all of the
    // bookkeeping that would normally nuke this view:
    //   - app-tile clicks / focus moves
    //   - the computerLost signal that pops AppView (the host tends to
    //     blip CS_OFFLINE for one polling tick because Sunshine's HTTP
    //     thread is busy with /steamswitch)
    // Bound by the busy overlay's `visible`.
    property bool steamSwitchInProgress: false

    // offline：true＝離線、false＝解除配對（§HOST-ASLEEP）
    function computerLost(offline)
    {
        if (appGrid.steamSwitchInProgress) {
            // Host is *probably* coming back in a moment — Sunshine's
            // HTTP thread is busy spawning steam.exe -shutdown / -login,
            // which can starve one /serverinfo polling tick on a busy
            // box.  Don't tear down the AppView: the next poll will
            // recover.  If the switch genuinely fails, the busy overlay
            // shows the error and the user can back out manually.
            console.log("[H.4] computerLost ignored — switch in progress")
            return
        }
        leaveForLostHost(offline === true)
    }

    // ── §HOST-ASLEEP（2026-12-17）：主機會閒置睡著 ──
    // 回到主機清單；離線的話由主機清單說明，並問要不要喚醒（原本直接彈回去，什麼都沒說）
    function leaveForLostHost(offline) {
        var uuid = appModel.hostUuid()
        var apps = {"showHidden": showHiddenGames}
        // 這一頁的對話框掛在視窗的 Overlay 上，不會跟著頁面離開
        hostCheckDialog.close()
        quitAppDialog.close()
        playChoiceDialog.close()
        takeoverDialog.close()
        vrInfoDialog.close()
        stackView.pop()
        var page = stackView.currentItem
        if (offline && page && page.showHostOffline) {
            page.showHostOffline(uuid, apps, "app-list")
        }
    }

    property var pendingLaunch: null      // 等主機回應之後要做的事（開串流的函式）
    property int hostCheckToken: 0

    // 真的要開串流之前先確認主機有回應：主機剛睡著時輪詢還沒發現，/launch 會等 120 秒才失敗。
    // 有回應時只多一趟往返；沒回應時 AppModel 把主機標成離線，走上面 computerLost 的流程，不送 /launch
    function launchWhenHostAwake(fn) {
        if (pendingLaunch) {
            return   // 上一次按下去的還在確認
        }
        var token = appModel.checkHostResponding()
        if (token === 0) {
            fn()
            return
        }
        pendingLaunch = fn
        hostCheckToken = token
        hostCheckDelay.restart()
    }

    function cancelPendingLaunch() {
        pendingLaunch = null
        hostCheckToken = 0
        hostCheckDelay.stop()
        hostCheckDialog.close()
    }

    Connections {
        target: appModel
        function onHostCheckFinished(token, responding) {
            if (token !== appGrid.hostCheckToken || !appGrid.pendingLaunch) {
                return
            }
            var fn = appGrid.pendingLaunch
            appGrid.cancelPendingLaunch()
            if (responding) {
                fn()
            }
            else if (appGrid.activated) {
                // 平常標成離線的那一刻就已經離開這一頁了（離開時 pendingLaunch 會清掉）。走到這裡是主機本來就標成離線
                appGrid.computerLost(true)
            }
        }
    }

    Timer {
        id: hostCheckDelay
        // 平常幾十毫秒就有結果，不要閃一下對話框
        interval: 400
        onTriggered: {
            if (appGrid.pendingLaunch) {
                hostCheckDialog.open()
            }
        }
    }

    NavigableMessageDialog {
        id: hostCheckDialog
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.Cancel
        showSpinner: true
        text: qsTr("Checking %1's status...").arg(appGrid.objectName)
        onRejected: appGrid.cancelPendingLaunch()
    }

    Component.onCompleted: {
        // Don't show any highlighted item until interacting with them.
        // We do this here instead of onActivated to avoid losing the user's
        // selection when backing out of a different page of the app.
        currentIndex = -1
        // §UI-DESKTOP-MODE：桌面模式「完全不經過 App 清單」要從 log 驗得到，所以 App 清單每次建立都記一行
        console.warn("[VIPLE-UI-NAV] app list opened host=" + objectName + " showHidden=" + showHiddenGames + " showGames=" + showGames)
    }

    // §UI-MENU-1201：雙擊主機卡片時，第一下推進這一頁，第二下落在這一頁、正好在游標下的那一格
    //（2026-12-01 測試時因此誤接了 host 上正在跑的遊戲）。PcView 推這一頁時帶上點主機的時間，
    // 之後一個系統雙擊間隔內的點擊不當成「開這個 app」。沒帶（0）就不擋
    property double hostClickMs: 0

    function clickTooSoon(what) {
        if (hostClickMs <= 0) {
            return false
        }
        var dt = Date.now() - hostClickMs
        if (dt < Qt.styleHints.mouseDoubleClickInterval) {
            console.warn("[VIPLE-UI-NAV] click ignored " + what + " " + Math.round(dt) + " ms after the host was clicked (double-click)")
            return true
        }
        return false
    }

    StackView.onActivated: {
        appModel.computerLost.connect(computerLost)
        activated = true

        // §HOST-ASLEEP：被影片頁、設定頁或串流蓋住的時候收不到 computerLost，回來時補查一次
        var lost = appModel.hostLostState()
        if (lost !== 0) {
            // 不要在 onActivated 裡直接 pop（StackView 還在完成這次轉場）
            Qt.callLater(function() {
                if (appGrid.activated && appModel.hostLostState() !== 0) {
                    appGrid.computerLost(appModel.hostLostState() === 1)
                }
            })
            return
        }
        ComputerManager.setOpenHost(appModel.hostUuid())

        // Highlight the first item if a gamepad is connected
        if (currentIndex === -1 && SdlGamepadKeyNavigation.getConnectedGamepads() > 0) {
            currentIndex = 0
        }

        if (!showGames && !showHiddenGames) {
            // Check if there's a direct launch app
            var directLaunchAppIndex = model.getDirectLaunchAppIndex();
            if (directLaunchAppIndex >= 0) {
                // Start the direct launch app if nothing else is running
                currentIndex = directLaunchAppIndex
                currentItem.launchOrResumeSelectedApp(false)
            }
            // §REVIEW-1215 R051：showGames 代表「這次進入已做過初始 direct-launch 判斷」。
            // 不論第一次有沒有找到都要設起來，否則在右鍵選單新設 Direct Launch 後，
            // 從別頁返回會再次進入這個分支而自動啟動。
            showGames = true
        }

        // §APP-FILTER：直接啟動的判斷用沒過濾的清單做完，才套記住的分頁
        applyRememberedFilter()
    }

    StackView.onDeactivating: {
        appModel.computerLost.disconnect(computerLost)
        activated = false
        // §HOST-ASLEEP
        cancelPendingLaunch()
        ComputerManager.setOpenHost("")
        // §UI-MENU-1201：換頁（串流、返回）時關掉開著的選單，回來時不會殘留
        closeOpenMenu("page-hidden")
    }

    // §UI-MENU-1201：同一時間只開一個選單；清單增刪、重排時關掉（見 PcView.qml 同一段）
    property var openMenu: null

    function noteMenuOpened(menu) {
        if (openMenu && openMenu !== menu) {
            openMenu.closeFor("another-menu")
        }
        openMenu = menu
    }

    function closeOpenMenu(reason) {
        if (openMenu) {
            openMenu.closeFor(reason)
        }
        openMenu = null
    }

    Connections {
        target: appModel
        function onModelAboutToBeReset() { appGrid.closeOpenMenu("list-reset") }
        function onRowsAboutToBeInserted() { appGrid.closeOpenMenu("list-changed") }
        function onRowsAboutToBeRemoved() { appGrid.closeOpenMenu("list-changed") }
        function onRowsAboutToBeMoved() { appGrid.closeOpenMenu("list-changed") }
        // §REVIEW-1215 R051：featuredAppIndex()／getRunningAppId() 是 Q_INVOKABLE，
        // QML binding 不會追蹤，靠這些 signal 推動 bannerRevision 重算橫幅
        function onDataChanged() { appGrid.bannerRevision++ }
        function onModelReset() { appGrid.bannerRevision++ }
        function onRowsInserted() { appGrid.bannerRevision++ }
        function onRowsRemoved() { appGrid.bannerRevision++ }
        function onRowsMoved() { appGrid.bannerRevision++ }
        function onLayoutChanged() { appGrid.bannerRevision++ }
    }

    // §VR-UNIFY：頭盔（available）是一份清單。非頭盔維持原本的 vrMode／shellActive 路徑
    readonly property bool unifiedList: VrLauncher.available

    function createModel()
    {
        var model = Qt.createQmlObject('import AppModel 1.0; AppModel {}', parent, '')
        // vrOnly 在融合清單裡會被忽略。video 磚只在這個建置有播放器時加（Windows 的 noxr 測試通常沒有）
        // §REVIEW-1215 SV-R051：不修——appModel 是持續繫結，這裡讀 vrMode，融合清單（頭盔）裡 setVrMode() 一呼叫就重建模型（選取與捲動位置消失）；頭盔介面的清單重建時機沒有頭盔可驗。
        // §REVIEW-1215 SV-R051：不修——模型的 parent 仍是 StackView（頁面 pop 後不會跟著銷毀）：改 parent 會動到模型的生命週期，
        // 交給 QuitSegue／StreamSegue 的頁面還在用它，要實跑整個開流、結束流程才確認得了
        model.initialize(ComputerManager, computerIndex, showHiddenGames, VrLauncher.vrMode,
                         VrLauncher.available, VrLauncher.playerAvailable)
        // §APP-FILTER：能不能開 VR 由 QML 設進 model（決定 vr、flat 分頁要不要出現）
        model.vrAvailable = VrLauncher.available
        return model
    }

    // ── §APP-FILTER：app 選單過濾器 ──────────────────────────────────────
    // 記住的分頁只在開頁時套一次（直接啟動判斷之後）；從別頁返回同一個 AppView 不重套
    property bool rememberedFilterApplied: false

    // 焦點在過濾列時，格線的選取先收起來、記住是哪個 app。過濾列就在格線這個 focus scope 裡面，格線重建清單時會把
    // 焦點塞給 currentItem：不收的話，在搜尋框打第一個字、清單一變，焦點就被搶走。按下回格線時再選回來
    property int parkedAppId: 0
    // 換分頁後原本選的不在，會先停在第一格（autoAppId）。那不是使用者選的，記住原本那一個（wantedAppId），
    // 切回來時選回它；不記的話會停在清單深處、只是剛好排第一的那一款
    property int wantedAppId: 0
    property int autoAppId: 0
    function selectedAppId() {
        var id = currentIndex >= 0 && appModel ? appModel.appIdAt(currentIndex) : 0
        return id !== 0 && id === autoAppId && wantedAppId !== 0 ? wantedAppId : id
    }
    function parkSelection() {
        if (currentIndex >= 0) {
            parkedAppId = selectedAppId()
            currentIndex = -1
        }
    }

    function filterBarHasFocus() {
        return isDescendantOf(Window.activeFocusItem, appFilterBar)
    }

    function restoreIndexAfterFilter(prevAppId, hadSelection, userInitiated) {
        wantedAppId = 0
        autoAppId = 0
        if (count === 0) {
            currentIndex = -1
            wantedAppId = prevAppId
            return
        }
        var idx = prevAppId !== 0 ? appModel.indexForAppId(prevAppId) : -1
        if (idx >= 0) {
            currentIndex = idx
        }
        // 用滑鼠點分頁、原本又沒有選取時不選：選了會跳出名稱提示，蓋住旁邊的分頁。接了手把就一定要有選取
        else if ((hadSelection || (userInitiated && SdlGamepadKeyNavigation.getConnectedGamepads() > 0))
                 && !filterBarHasFocus()) {
            currentIndex = 0
            if (prevAppId !== 0) {
                wantedAppId = prevAppId
                autoAppId = appModel.appIdAt(0)
            }
        }
        // 都不是：開頁套記住的分頁、原本沒有選取，就不要亮起第一格（跟原本開頁的行為一樣）
        if (userInitiated) {
            // 使用者改過濾時捲到頂端。延後一拍：currentIndex 先讓格線對齊選到的項目，之後再回頂端
            Qt.callLater(function() {
                if (appGrid.count > 0) {
                    // positionViewAtBeginning() 不算上邊距，第一排會被過濾列蓋住
                    appGrid.forceLayout()
                    appGrid.contentY = appGrid.originY - appGrid.topMargin
                }
            })
        }
    }

    // 套一次過濾：選取還在就選它、不在就選第一個；沒有結果時焦點留在原處（搜尋框），不搶
    function applyFilter(tab, text, userInitiated) {
        if (!appModel) {
            return
        }
        var prevAppId = selectedAppId()
        var hadSelection = currentIndex >= 0
        if (!hadSelection && wantedAppId !== 0 && !filterBarHasFocus()) {
            // 上一次過濾完沒有任何結果，選取是那時候收掉的
            prevAppId = wantedAppId
            hadSelection = true
        }
        appModel.setFilter(tab, text)
        restoreIndexAfterFilter(prevAppId, hadSelection, userInitiated === true)
    }

    function applyRememberedFilter() {
        if (rememberedFilterApplied || !appModel || appModel.filterBarVisible !== true) {
            return
        }
        rememberedFilterApplied = true
        var prevAppId = currentIndex >= 0 ? appModel.appIdAt(currentIndex) : 0
        var hadSelection = currentIndex >= 0
        appModel.applyRememberedTab()
        restoreIndexAfterFilter(prevAppId, hadSelection, false)
    }

    function showAll() {
        applyFilter("all", "", true)
    }

    // 有對話框或選單開著時不接 LB／RB 與 Ctrl+F：訊號是全域的，這一頁不在最上層也不接
    function anyBlockingUiOpen() {
        return playChoiceDialog.visible || takeoverDialog.visible || quitAppDialog.visible
            || vrInfoDialog.visible || hostCheckDialog.visible || steamSwitchErrorDialog.visible
            || (openMenu && openMenu.visible) || steamProfileCombo.popup.visible
    }

    function stepTabFromGamepad(direction) {
        if (!activated || steamSwitchInProgress || !appModel || appModel.filterBarVisible !== true) {
            return
        }
        if (stackView.currentItem !== appGrid || anyBlockingUiOpen()) {
            return
        }
        var tabs = appModel.filterTabs
        if (!tabs || tabs.length < 2) {
            return
        }
        var idx = tabs.indexOf(appModel.filterTab)
        var next = Math.min(Math.max(idx + direction, 0), tabs.length - 1)
        if (next === idx) {
            return   // 到頭就停，不繞圈
        }
        applyFilter(tabs[next], appFilterBar.currentSearchText(), true)
    }

    function isDescendantOf(item, ancestor) {
        for (var p = item; p; p = p.parent) {
            if (p === ancestor) {
                return true
            }
        }
        return false
    }

    // 過濾列按上 → 工具列。沿焦點鏈往回跳過這一頁自己的項目（Steam 帳號下拉也在裡面，
    // 它的上下鍵會直接改選項，焦點不可以落到它上面）
    function focusToolbarButton() {
        var item = appFilterBar.currentTabItem || appFilterBar.searchField
        for (var i = 0; i < 200 && item; i++) {
            item = item.nextItemInFocusChain(false)
            if (!item || isDescendantOf(item, appGrid)) {
                continue
            }
            if (item.visible && item.enabled) {
                item.forceActiveFocus(Qt.TabFocus)
                return true
            }
        }
        return false
    }

    // 過濾列按下 → 回格線的目前項目（格線是 focus scope，對 currentItem 呼叫 forceActiveFocus）。
    // 沒有結果時走到「顯示全部」
    function focusGridCurrentItem() {
        if (count === 0) {
            if (showAllButton.visible) {
                showAllButton.forceActiveFocus(Qt.TabFocus)
                return true
            }
            return false
        }
        forceLayout()   // 剛改過過濾時格子還沒建出來
        if (!currentItem) {
            // 進過濾列之前選的 app 還在就回到它，不在（或還沒選過）就選第一格；等格子建出來再把焦點放過去
            var parked = parkedAppId !== 0 ? appModel.indexForAppId(parkedAppId) : -1
            parkedAppId = 0
            currentIndex = Math.max(parked, 0)
            Qt.callLater(function() {
                if (appGrid.currentItem) {
                    appGrid.currentItem.forceActiveFocus()
                }
            })
            return true
        }
        currentItem.forceActiveFocus()
        return true
    }

    // 有搜尋字時 Esc／返回先清掉搜尋字（分頁留著），再按一次才離開頁面
    function clearSearchIfAny() {
        var fieldText = appFilterBar.currentSearchText()
        var modelText = appModel ? appModel.filterText : ""
        if (fieldText.length === 0 && (!modelText || modelText.length === 0)) {
            return false
        }
        appFilterBar.clearSearch()
        return true
    }

    // 寫了 onEscapePressed／onBackPressed，accepted 預設就是 true：沒有搜尋字時要自己放行，StackView 才會離開這一頁
    Keys.onEscapePressed: function(event) {
        event.accepted = appGrid.clearSearchIfAny()
    }
    Keys.onBackPressed: function(event) {
        event.accepted = appGrid.clearSearchIfAny()
    }
    // 用滑鼠進來時沒有選取任何遊戲，按上原本沒有反應；有選取時由那一格自己處理
    Keys.onUpPressed: function(event) {
        event.accepted = currentIndex < 0 && appFilterBar.visible && !filterBarHasFocus()
                && appFilterBar.focusCurrentTab()
    }

    // LB／RB 切分頁（守門在 stepTabFromGamepad 裡）
    Connections {
        target: SdlGamepadKeyNavigation
        ignoreUnknownSignals: true  // 既有測試的替身沒有這個訊號

        function onTabRequested(direction) {
            appGrid.stepTabFromGamepad(direction)
        }
    }

    Shortcut {
        sequence: "Ctrl+F"
        onActivated: {
            if (!appGrid.activated || appGrid.steamSwitchInProgress) {
                return
            }
            if (stackView.currentItem !== appGrid || appGrid.anyBlockingUiOpen()) {
                return
            }
            // 沒有過濾列（項目不到 12 個）時 focusSearch 回 false，什麼都不做
            appFilterBar.focusSearch()
        }
    }

    // §VR-PREFLIGHT：VR 串流一律從這裡開（直接開、先結束舊 app 再開、接管，三條路都是）。回傳一個函式，
    // 呼叫它才真的開；主機目前的位址與埠在這裡就讀好，因為「先結束舊 app」那條路是結束完成之後才由 QuitSegue
    // 呼叫的。VrLauncher.launch() 會先量到主機的往返時間，太慢時不開子行程，改由 main.qml 的 vrPreflightDialog
    // 說明並等使用者決定（對話框放在 main.qml：等待期間這一頁可能已經被收掉）。
    // playVr／appId 只有融合清單用。非頭盔仍看建立當下的 vrMode（測試會在按「是」時讀一次位址，不是結束之後）。
    function vrLaunchFn(appName, takeover, playVr, appId) {
        var launcher = VrLauncher
        var target = appModel.vrLaunchTarget()
        if (!unifiedList) {
            // §VR-SHELL：VR 介面裡的桌面模式也開子行程（XR 虛擬螢幕），不在介面行程裡開平面視窗
            var desktop = !VrLauncher.vrMode
            return function() {
                if (desktop) {
                    launcher.launchDesktop(target.address, appName, takeover, target.uuid)
                }
                else {
                    launcher.launch(target.address, target.host, target.port, appName, takeover)
                }
            }
        }
        var asDesktop = playVr !== true
        var notedId = appId
        return function() {
            if (asDesktop) {
                // 讓 preflightPassed 的 vrMode 檢查跟這一次的選擇一致。已經是 false 時 setVrMode 不做事
                launcher.setVrMode(false)
                if (launcher.launchDesktop(target.address, appName, takeover, target.uuid)) {
                    appModel.noteRunningMode(notedId, false)
                }
            }
            else {
                // launch() 在 vrMode 為假時直接拒絕。setVrMode(true) 在已經是 true 時回 false，還是要呼叫 launch
                launcher.setVrMode(true)
                if (launcher.launch(target.address, target.host, target.port, appName, takeover)) {
                    appModel.noteRunningMode(notedId, true)
                }
            }
        }
    }

    // §VR-SHELL：這一次串流開子行程。融合清單兩種開法都是子行程；非頭盔仍是 VR 模式或頭盔殼層
    function streamInChild() {
        if (unifiedList) {
            return true
        }
        return VrLauncher.vrMode || VrLauncher.shellActive
    }

    // 主機不能開 PCVR 的說明。空字串＝可以。融合清單的可選遊戲在這裡不跳對話框，改開虛擬螢幕
    function vrBlockText() {
        if (VrLauncher.blockedReason !== "") {
            return VrLauncher.blockedReason
        }
        return appModel.vrUnavailableReason()
    }

    // "vr"／"desktop"／"ask"／"blocked"
    function decidePlayMode(appId, kind, runningId) {
        var blocked = vrBlockText() !== ""
        var resuming = runningId !== 0 && runningId === appId
        if (resuming) {
            if (kind === "only") {
                return blocked ? "blocked" : "vr"
            }
            if (kind === "flat") {
                return "desktop"
            }
            var noted = appModel.notedRunningMode(appId)
            if (noted === 1) {
                return blocked ? "blocked" : "vr"
            }
            if (noted === 0) {
                return "desktop"
            }
            // 分不出這次是用哪一種開的：可選的再問一次。主機不能串 VR 時不問，直接虛擬螢幕
            return blocked ? "desktop" : "ask"
        }
        if (kind === "only") {
            return blocked ? "blocked" : "vr"
        }
        if (kind === "optional") {
            return blocked ? "desktop" : "ask"
        }
        return "desktop"
    }

    function openPlayChoice(quitExisting, takeover, appId, appName) {
        // §REVIEW-1215 R051：對話框只保存穩定的 appId，確認時再反查目前列號，避免清單重排後啟動別的 App
        playChoiceDialog.quitExisting = quitExisting
        playChoiceDialog.takeover = takeover
        playChoiceDialog.appId = appId
        playChoiceDialog.appName = appName
        playChoiceDialog.open()
    }

    // §REVIEW-1215 R051：延遲確認的動作都用 appId 在當下模型反查列號；找不到就提示並中止
    function resolveAppIndexOrWarn(appId) {
        var idx = appModel.indexForAppId(appId)
        if (idx < 0) {
            console.warn("[VIPLE-UI-NAV] app no longer available appId=" + appId)
            vrInfoDialog.text = qsTr("That app is no longer available on this host.")
            vrInfoDialog.open()
        }
        return idx
    }

    function launchAt(appId, quitExisting, takeover, playVr) {
        var appIndex = resolveAppIndexOrWarn(appId)
        if (appIndex < 0) {
            return
        }
        // 這個檔 import QtQuick 2.9：GridView.itemAtIndex（2.13 才有）在這裡不存在，頭盔上按下「Play in VR」會丟 ReferenceError、
        // 什麼都不啟動（2026-11-28 頭盔實測）。改用 currentItem——設了 currentIndex，GridView 一定會把那一格建出來。
        appGrid.currentIndex = appIndex
        var item = appGrid.currentItem
        if (item && item.launchOrResumeSelectedApp) {
            item.launchOrResumeSelectedApp(quitExisting, takeover, playVr)
        }
    }

    // 在這個行程裡開平面串流。以 appId 反查目前列號（§REVIEW-1215 R051）
    function pushStream(appId, takeover, isResume) {
        var idx = resolveAppIndexOrWarn(appId)
        if (idx < 0) {
            return
        }
        var component = Qt.createComponent("StreamSegue.qml")
        var segue = component.createObject(stackView, {
                                               "appName": appModel.nameAt(idx),
                                               "session": appModel.createSessionForApp(idx, takeover),
                                               "isResume": isResume
                                           })
        stackView.push(segue)
    }

    // VideoView 的型別不要寫在這一頁（QML 測試沒有把它放進型別表）。外殼有 openVideoPage 就用，否則直接 push 網址
    function openVideoPage() {
        var host = stackView.parent
        if (host && host.openVideoPage) {
            host.openVideoPage()
            return
        }
        stackView.push("qrc:/gui/VideoView.qml")
    }

    model: appModel

    // Hero click: launch (or resume) the featured app via the same
    // delegate path a tile click would. The delegate's
    // launchOrResumeSelectedApp() encapsulates the full logic so we
    // just forward to it after moving currentIndex onto the
    // featured row.
    function activateFeatured() {
        if (clickTooSoon("featured")) {
            return
        }
        var idx = appModel.featuredAppIndex();
        if (idx < 0) return;
        appGrid.currentIndex = idx;
        if (appGrid.currentItem && appGrid.currentItem.launchOrResumeSelectedApp) {
            appGrid.currentItem.launchOrResumeSelectedApp(true);
        } else if (appGrid.currentItem) {
            appGrid.currentItem.clicked();
        }
    }

    // §REVIEW-1215 R051：橫幅文字與執行狀態用 bannerRevision 當依賴，避免 Q_INVOKABLE 呼叫
    // 不建立 model signal 依賴而停在舊值（和實際點擊目標不一致）
    function featuredNameForRevision(rev) {
        if (rev < 0) return "";
        return appModel.nameAt(appModel.featuredAppIndex());
    }

    function sessionActiveForRevision(rev) {
        if (rev < 0) return false;
        return appModel.getRunningAppId() !== 0;
    }

    // VipleStream H.4 v1.2.108: bar is no longer in the GridView header
    // (which scrolls with content and disappears the moment GridView
    // auto-positions to a non-zero index — e.g. resuming the running
    // app, gamepad-set currentIndex=0 hop, etc.).  See `pinnedSteamBar`
    // declared as a direct CenteredGridView child near the bottom of
    // this file: GridView treats non-delegate non-header children as
    // viewport-anchored siblings rather than scroll-content children,
    // which is the closest thing GridView has to ListView's
    // `headerPositioning: ListView.OverlayHeader`.

    // VipleStream §03 Bold library masthead — matches §01 Bold on
    // PcView (see v1.2.37 commit message). Collapsed on Safe so
    // the existing packed grid is untouched.
    header: Component {
        Rectangle {
            id: libraryBanner
            // 過濾中收起最上面的大橫幅，把位置讓給過濾列與結果
            visible: appGrid.bold && appGrid.count > 0 && !appGrid.appModel.filterActive
            // §HERO-FIT：頁首從左邊距之後開始排，寬度要扣掉兩側邊距，不然右緣會超出畫面
            width: appGrid.width - appGrid.leftMargin - appGrid.rightMargin
            height: visible ? 260 : 0
            color: "#0D0F0B"   // ink

            property string featuredName:
                visible ? appGrid.featuredNameForRevision(appGrid.bannerRevision) : ""

            // Responsive breakpoint — see PcView heroBanner.wide for
            // the rationale. Narrow windows collapse the tape and
            // use compact headline size so the banner looks OK in
            // portrait-ish windows and on phones.
            readonly property bool wide: width > 700

            MouseArea {
                anchors.fill: parent
                cursorShape: libraryBanner.featuredName !== "" ? Qt.PointingHandCursor : Qt.ArrowCursor
                onClicked: appGrid.activateFeatured()
                hoverEnabled: true
            }

            Image {
                anchors.fill: parent
                source: "qrc:/res/vs_diag_stripe.svg"
                fillMode: Image.Tile
                sourceSize: Qt.size(24, 24)
                opacity: 0.65
            }
            Rectangle {
                anchors.fill: parent
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#CC0D0F0B" }
                    GradientStop { position: 0.4; color: "#550D0F0B" }
                    GradientStop { position: 1.0; color: "#CC0D0F0B" }
                }
            }

            Column {
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.leftMargin: 32
                anchors.topMargin: 22
                spacing: 6

                Text {
                    text: "◤ " + qsTr("LIBRARY")
                    font.family: "Space Grotesk"
                    font.pointSize: libraryBanner.wide ? 34 : 24
                    font.bold: true
                    font.letterSpacing: -1.4
                    color: "#D4FF3A"
                }
                Text {
                    // objectName on AppView is the host PC's name —
                    // surface it in the subtitle like the §03 mock.
                    text: (appGrid.objectName || qsTr("HOST")).toUpperCase() +
                          "  ·  " + appGrid.count + " " + qsTr("TITLES")
                    textFormat: Text.PlainText  // §REVIEW-1213 M8：主機名稱
                    font.family: "IBM Plex Mono"
                    font.pointSize: 10
                    font.letterSpacing: 1.8
                    color: "#8B8E7E"
                }
                // Mono stat strip — running / last-played state.
                Text {
                    property bool running: appGrid.sessionActiveForRevision(appGrid.bannerRevision)
                    text: (running ? qsTr("● SESSION ACTIVE") : qsTr("IDLE")) +
                          "   ·   " +
                          (libraryBanner.featuredName !== ""
                              ? qsTr("TAP HERO TO LAUNCH")
                              : qsTr("NO TITLES"))
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.6
                    color: running ? "#D4FF3A"
                                   : (libraryBanner.featuredName !== "" ? "#F2F5E1" : "#FF5A4E")
                }
            }

            Column {
                anchors.left: parent.left
                anchors.bottom: parent.bottom
                anchors.leftMargin: 32
                anchors.bottomMargin: 20
                spacing: 4
                // Leave room for tape on wide; use full width on narrow.
                width: (libraryBanner.wide ? libraryBanner.width - 380
                                           : libraryBanner.width - 64)

                Text {
                    // §REVIEW-1215 SV-R051：原本的 ("0" + count).slice(-2) 只留最後兩個字元，100 款以上會顯示成「00」「40」
                    text: qsTr("FEATURED") + " · 01 / " + (appGrid.count < 10 ? "0" : "") + appGrid.count
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.8
                    color: "#D4FF3A"
                }
                Text {
                    visible: libraryBanner.featuredName !== ""
                    text: libraryBanner.featuredName.toUpperCase()
                    textFormat: Text.PlainText  // §REVIEW-1127 qt_ui #2：應用程式名稱來自 host
                    font.family: "Space Grotesk"
                    font.pointSize: libraryBanner.wide ? 46 : 28
                    font.bold: true
                    font.letterSpacing: libraryBanner.wide ? -2.4 : -1.2
                    color: "#F2F5E1"
                    width: parent.width
                    elide: Text.ElideRight
                }
                Text {
                    visible: libraryBanner.featuredName === ""
                    text: qsTr("PICK A TITLE TO LAUNCH")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 11
                    font.letterSpacing: 2.0
                    color: "#F2F5E1"
                }
            }

            // Rotated tape — wide-only so narrow / portrait windows
            // don't get a broken-looking clipped sticker.
            Rectangle {
                visible: libraryBanner.wide
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.rightMargin: -6
                anchors.topMargin: 64
                width: Math.max(260, libraryTapeText.implicitWidth + 40)
                height: 36
                color: "#F2F5E1"
                rotation: -3
                transformOrigin: Item.Center

                Text {
                    id: libraryTapeText
                    anchors.centerIn: parent
                    text: qsTr("LAUNCH · TO · STREAM")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 11
                    font.bold: true
                    font.letterSpacing: 3.0
                    color: "#0D0F0B"
                }
            }

            Rectangle {
                id: libraryLivePip
                visible: libraryBanner.wide
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.rightMargin: 28
                anchors.topMargin: 28
                width: 12; height: 12; radius: 2
                color: "#D4FF3A"
                SequentialAnimation on opacity {
                    // §PERF-1113：橫幅隱藏（預設 DV_SAFE）或頁面不在最上層時不跑，否則每個 tick 都要求重畫；
                    // 頭盔 VR 介面上一律不跑（見 PcView.qml 同一處）
                    running: libraryLivePip.visible && !VrLauncher.shellActive
                    loops: Animation.Infinite
                    NumberAnimation { from: 1.0; to: 0.35; duration: 900 }
                    NumberAnimation { from: 0.35; to: 1.0; duration: 900 }
                }
            }

        }
    }

    delegate: NavigableItemDelegate {
        width: appGrid.bold ? 300 : 220
        height: appGrid.bold ? 400 : 287
        grid: appGrid
        // §APP-FILTER：最上面一列按上先到過濾列目前的分頁；過濾列沒出現時不設
        filterBar: appFilterBar.visible ? appFilterBar : null

        property alias appContextMenu: appContextMenuLoader.item
        property alias appNameText: appNameTextLoader.item

        // Dim the app if it's hidden
        opacity: model.hidden ? 0.4 : 1.0

        // Bold-only outer stripe frame: fills the entire delegate
        // cell so the 10dp margin around the box art shows an ink
        // stripe pattern, giving every tile (boxart or not) the §03
        // Bold magazine frame. Real box art still covers the centre
        // unchanged.
        Rectangle {
            visible: appGrid.bold && !appIcon.isPlaceholder
            anchors.fill: parent
            color: "#0D0F0B"   // ink

            Image {
                anchors.fill: parent
                source: "qrc:/res/vs_diag_stripe_overlay.svg"
                fillMode: Image.Tile
                sourceSize: Qt.size(24, 24)
                opacity: 0.35
            }
        }

        // VipleStream: when the box art is the generic GFE / fallback
        // placeholder AND we're in Bold, replace the boring grey
        // placeholder with the editorial coloured diagonal-stripe card
        // from the mock. Each tile picks its own hue from its index
        // so the library feels like a magazine spread.
        Rectangle {
            id: placeholderStripe
            visible: appIcon.isPlaceholder && appGrid.bold
            anchors.horizontalCenter: parent.horizontalCenter
            y: 10
            width: appGrid.bold ? 280 : 200
            height: appGrid.bold ? 373 : 267
            color: Qt.hsla(((index * 53) % 360) / 360.0, 0.35, 0.22, 1.0)

            Image {
                anchors.fill: parent
                source: "qrc:/res/vs_diag_stripe_overlay.svg"
                fillMode: Image.Tile
                sourceSize: Qt.size(24, 24)
            }

            // Tiny lime "§NN" folio top-right of the card.
            Text {
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.margins: 8
                text: "§ " + (index < 9 ? "0" + (index + 1) : (index + 1))
                font.family: "IBM Plex Mono"
                font.pointSize: 9
                font.letterSpacing: 1.4
                color: "#D4FF3A"
            }
        }

        Image {
            property bool isPlaceholder: model.videoShortcut === true

            // Hide the raw placeholder image when the striped card is
            // taking its place — the appNameTextLoader still draws
            // the title on top.
            visible: !placeholderStripe.visible

            id: appIcon
            anchors.horizontalCenter: parent.horizontalCenter
            y: 10
            // Bold scales the box-art ~35% bigger to match the
            // roomier cell; Safe keeps the packed grid proportions.
            // §PERF-1113：寬高改成宣告式（原本在 onSourceSizeChanged 裡才設）。封面改非同步解碼後，
            // 載入完成前也要有尺寸——名稱文字與「繼續／結束」按鈕都錨在這張圖上
            width: appGrid.bold ? 280 : 200
            height: appGrid.bold ? 373 : 267
            source: model.boxart
            // §PERF-1113：快取的封面不在 GUI 執行緒解碼（一頁約 20 張，同步解開頁要卡 80～130 ms，捲動每列再卡一次）。
            // 不設 sourceSize：下面的佔位圖判斷要看原始尺寸，綁自己的寬高還會讓每格解兩次
            asynchronous: true

            onSourceSizeChanged: {
                // Nearly all of Nvidia's official box art does not match the dimensions of placeholder
                // images, however the one known exception is Overcooked. Therefore, we only execute
                // the image size checks if this is not an app collector game. We know the officially
                // supported games all have box art, so this check is not required.
                // §REVIEW-1104：role 名稱是 appCollectorGame，isAppCollectorGame 永遠是 undefined，佔位圖判斷對每款遊戲都跑
                if (model.videoShortcut === true ||
                        (!model.appCollectorGame &&
                    ((sourceSize.width === 130 && sourceSize.height === 180) || // GFE 2.0 placeholder image
                     (sourceSize.width === 628 && sourceSize.height === 888) || // GFE 3.0 placeholder image
                     (sourceSize.width === 200 && sourceSize.height === 266))))  // Our no_app_image.png
                {
                    isPlaceholder = true
                }
                else
                {
                    isPlaceholder = false
                }
            }

            // Display a tooltip with the full name if it's truncated
            // §REVIEW-1127 qt_ui #2：附加的 ToolTip 是全程式共用的一個、文字格式是 AutoText，應用程式名稱會被當成 HTML。
            // 改用這張圖自己的 ToolTip，內容設成純文字（同 StreamSegue 的 toast）；寬度上限比照 AppContent 對共用 ToolTip 的 400
            ToolTip {
                id: appNameToolTip
                text: model.videoShortcut === true ? qsTr("Video") : model.name
                delay: 1000
                timeout: 5000
                // 放在這一格裡面的下緣；預設在格子上方，第一排的提示會蓋住過濾列的分頁
                y: appIcon.height - height - 8
                visible: (appIcon.parent.hovered || appIcon.parent.highlighted) && (!appNameText || appNameText.truncated)
                width: Math.min(implicitWidth, 400 + leftPadding + rightPadding)
                Component.onCompleted: {
                    if (contentItem) {
                        contentItem.textFormat = Text.PlainText
                    }
                }
            }
        }

        Loader {
            active: model.running
            asynchronous: true
            anchors.fill: appIcon

            sourceComponent: Item {
                RoundButton {
                    // Don't steal focus from the toolbar buttons
                    focusPolicy: Qt.NoFocus

                    anchors.horizontalCenterOffset: appIcon.isPlaceholder ? -47 : 0
                    anchors.verticalCenterOffset: appIcon.isPlaceholder ? -75 : -60
                    anchors.centerIn: parent
                    implicitWidth: 85
                    implicitHeight: 85

                    icon.source: "qrc:/res/play_arrow_FILL1_wght700_GRAD200_opsz48.svg"
                    icon.width: 75
                    icon.height: 75

                    onClicked: {
                        if (appGrid.clickTooSoon("resume=" + model.name)) {
                            return
                        }
                        launchOrResumeSelectedApp(true)
                    }

                    ToolTip.text: qsTr("Resume Game")
                    ToolTip.delay: 1000
                    ToolTip.timeout: 3000
                    ToolTip.visible: hovered

                    Material.background: "#D0808080"
                }

                RoundButton {
                    // Don't steal focus from the toolbar buttons
                    focusPolicy: Qt.NoFocus

                    anchors.horizontalCenterOffset: appIcon.isPlaceholder ? 47 : 0
                    anchors.verticalCenterOffset: appIcon.isPlaceholder ? -75 : 60
                    anchors.centerIn: parent
                    implicitWidth: 85
                    implicitHeight: 85

                    icon.source: "qrc:/res/stop_FILL1_wght700_GRAD200_opsz48.svg"
                    icon.width: 75
                    icon.height: 75

                    onClicked: {
                        if (appGrid.clickTooSoon("quit=" + model.name)) {
                            return
                        }
                        doQuitGame()
                    }

                    ToolTip.text: qsTr("Quit Game")
                    ToolTip.delay: 1000
                    ToolTip.timeout: 3000
                    ToolTip.visible: hovered

                    Material.background: "#D0808080"
                }
            }
        }

        Loader {
            id: appNameTextLoader
            active: appIcon.isPlaceholder && model.videoShortcut !== true  // Video 磚自己畫封面（見下方）

            // This loader is not asynchronous to avoid noticeable differences
            // in the time in which the text loads for each game.

            width: appIcon.width
            height: model.running ? 175 : appIcon.height

            anchors.left: appIcon.left
            anchors.right: appIcon.right
            anchors.bottom: appIcon.bottom

            sourceComponent: Column {
                id: appNameText
                // Column positions children; expose `truncated` so the outer
                // Image's ToolTip trigger still works (binds to appNameText.truncated).
                property bool truncated: gameNameLabel.truncated

                spacing: 4
                leftPadding: 16
                rightPadding: 16
                topPadding: appNameTextLoader.height * 0.32  // push towards centre

                Label {
                    // Editorial meta above the title: "§ NN · LIBRARY"
                    text: "§ " + (index < 9 ? "0" + (index + 1) : (index + 1)) + " · " + qsTr("LIBRARY")
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    font.letterSpacing: 1.2
                    color: "#8B8E7E"    // vs mute
                    width: appNameTextLoader.width - 32
                    horizontalAlignment: Text.AlignHCenter
                }

                Label {
                    id: gameNameLabel
                    // C++ 的名稱固定是 "Video"（排序用）。畫面上的字走翻譯
                    text: model.videoShortcut === true ? qsTr("Video") : model.name
                    textFormat: Text.PlainText  // §REVIEW-1127 qt_ui #2：應用程式名稱來自 host，不當成 HTML
                    font.pointSize: 18
                    font.bold: true
                    font.letterSpacing: -0.3
                    color: "#F2F5E1"    // vs paper
                    width: appNameTextLoader.width - 32
                    verticalAlignment: Text.AlignVCenter
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    elide: Text.ElideRight
                }
            }
        }

        // §VR-UNIFY：會進 VR 的磚。顏色對 Theme.lime／Theme.limeInk。不要綁 window.theme——QML 測試沒有 theme
        Rectangle {
            id: vrKindBadge
            // §VR-NEEDS-VR-MSG：平面清單（非頭盔、非 VR 模式）也標出純 VR 的遊戲，點下去只會看到說明
            visible: (appGrid.unifiedList && (model.vrKind === "only" || model.vrKind === "optional")) ||
                     (!appGrid.unifiedList && !VrLauncher.vrMode && model.vrKind === "only")
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.margins: 10
            z: 5
            width: vrKindLabel.implicitWidth + 14
            height: vrKindLabel.implicitHeight + 6
            color: "#D4FF3A"    // Theme.lime
            radius: height / 2

            Label {
                id: vrKindLabel
                anchors.centerIn: parent
                text: qsTr("VR")
                font.family: "IBM Plex Mono"
                font.pointSize: 8
                font.bold: true
                font.letterSpacing: 1.2
                color: "#1A2300"    // Theme.limeInk
            }
        }

        // §VR-UNIFY：Video 磚的外觀比照 Desktop／Steam 那種「漸層底＋白色圖示＋大寫字」的封面（那兩張是 server 給的圖，
        // Video 不是 host 的 app，所以在這裡畫）。蓋在條紋佔位卡上面；圖示是和 desktop_windows 同一套的 Material movie。
        Rectangle {
            visible: model.videoShortcut === true
            anchors.fill: appIcon
            z: 2
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "#3A2E4A" }
                GradientStop { position: 1.0; color: "#7A6A8A" }
            }

            Image {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: -parent.height * 0.08
                source: "qrc:/res/ic_movie_white_48px.svg"
                sourceSize: Qt.size(parent.width * 0.42, parent.width * 0.42)
                width: parent.width * 0.42
                height: width
                fillMode: Image.PreserveAspectFit
            }

            Label {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: parent.height * 0.16
                width: parent.width - 24
                text: qsTr("Video").toUpperCase()
                textFormat: Text.PlainText
                font.bold: true
                font.pixelSize: Math.round(parent.width * 0.125)
                font.letterSpacing: 3
                color: "#FFFFFF"
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideRight
            }
        }

        // Editorial "● PLAYING" badge — lime block in the top-right corner,
        // visible whenever the game is currently running.
        Rectangle {
            id: playingBadge
            visible: model.running
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 10
            z: 5
            width: playingLabel.implicitWidth + 14
            height: playingLabel.implicitHeight + 6
            color: "#D4FF3A"    // vs lime
            radius: 0

            Label {
                id: playingLabel
                anchors.centerIn: parent
                text: "● " + qsTr("PLAYING")
                font.family: "IBM Plex Mono"
                font.pointSize: 8
                font.bold: true
                font.letterSpacing: 1.4
                color: "#1A2300"    // vs lime-ink
            }
        }

        // playVr：true／false＝這一次已經選好（對話框或接續）。沒帶＝依種類決定，可選的遊戲會先問
        function launchOrResumeSelectedApp(quitExistingApp, takeover, playVr)
        {
            if (model.videoShortcut === true) {
                appGrid.openVideoPage()
                return
            }

            var runningId = appModel.getRunningAppId()
            var wantVr = false

            if (!appGrid.unifiedList) {
                // §VR-LAUNCHER：VR 模式先確認這台主機能串 VR（宣告 PCVR、不是只能走 relay、在線）。
                // 不擋的話子行程會退回平面串流，而無頭的子行程看不到平面畫面。
                // 非頭盔不看 blockedReason（vrMode 在開不了 VR 的平台設不了 true）
                if (VrLauncher.vrMode) {
                    var vrReason = appModel.vrUnavailableReason()
                    if (vrReason !== "") {
                        vrInfoDialog.text = vrReason
                        vrInfoDialog.open()
                        return
                    }
                }
                wantVr = VrLauncher.vrMode
                // §VR-NEEDS-VR-MSG（2026-12-13）：平面方式開純 VR 遊戲，host 一定回 400 VR_NEEDS_VR_CLIENT。
                // 先在這裡說明要從頭盔用 VR 開，不送出注定失敗的 /launch（使用者曾 10 分鐘內重試 4 次）
                if (!wantVr && model.vrKind === "only") {
                    console.warn("[VIPLE-VR-LIST] flat launch of a VR-only app blocked in the client app=" + model.name)
                    vrInfoDialog.text = qsTr("\"%1\" is a VR game and can't be streamed to a flat screen.\n\n" +
                                             "Start it in VR from a headset (Steam Frame or Meta Quest) with VipleStream.")
                                        .arg(model.name)
                    vrInfoDialog.open()
                    return
                }
            }
            else {
                var kind = model.vrKind
                // 手寫的 Desktop 永遠走虛擬螢幕。同名的 Steam 遊戲有 source，不在這裡
                if (model.name === "Desktop" && !model.source) {
                    kind = "flat"
                }
                if (kind !== "only" && kind !== "optional" && kind !== "flat") {
                    // 舊 server 沒有 VrKind：IsVr 當成 optional
                    kind = model.isVr ? "optional" : "flat"
                }
                if (playVr === true || playVr === false) {
                    wantVr = playVr
                    // 選了 VR 之後主機變成不能串：純 VR 顯示原因，不要改開虛擬螢幕（host 上會跑一個沒有頭盔的 VR 遊戲）
                    if (wantVr && appGrid.vrBlockText() !== "") {
                        vrInfoDialog.text = appGrid.vrBlockText()
                        vrInfoDialog.open()
                        return
                    }
                }
                else {
                    var decision = appGrid.decidePlayMode(model.appid, kind, runningId)
                    if (decision === "ask") {
                        appGrid.openPlayChoice(quitExistingApp, takeover || false, model.appid, model.name)
                        return
                    }
                    if (decision === "blocked") {
                        vrInfoDialog.text = appGrid.vrBlockText()
                        vrInfoDialog.open()
                        return
                    }
                    wantVr = decision === "vr"
                }
            }

            // §M.2: 檢查 session 是否被其他裝置佔用
            if (runningId !== 0 && !takeover) {
                var ownerUuid = appModel.getSessionOwnerUuid()
                var ownerName = appModel.getSessionOwnerName()
                var localUuid = appModel.getLocalUniqueId()

                // owner 非空且不是自己 → 需要接管確認。
                // §M.2-SELF：「是不是自己」以 host 的判斷為準（它認得我們的憑證）。ownerUuid 是 host 配對紀錄的編號，
                // 和 localUuid 本來就不是同一種東西；只有新的 host 會在擁有者是我們時把它換成我們的 uniqueid
                if (ownerUuid !== "" && ownerUuid !== localUuid && !appModel.isSessionOwnedByCaller()) {
                    takeoverDialog.ownerName = ownerName || ownerUuid
                    takeoverDialog.targetAppName = model.name
                    takeoverDialog.targetAppId = model.appid
                    takeoverDialog.playVr = wantVr
                    takeoverDialog.open()
                    return
                }
            }

            if (runningId !== 0 && runningId !== model.appid) {
                if (quitExistingApp) {
                    quitAppDialog.appName = appModel.getRunningAppName()
                    // §VR-LAUNCHER：結束舊 app 後不在 GUI 行程裡串流，改開子行程
                    quitAppDialog.segueToStream = !appGrid.streamInChild()
                    quitAppDialog.launchVrAfter = appGrid.streamInChild()
                    quitAppDialog.nextAppName = model.name
                    quitAppDialog.nextAppId = model.appid
                    quitAppDialog.playVr = wantVr
                    quitAppDialog.open()
                }

                return
            }

            // VipleStream 2.0 §VR-LAUNCHER：子行程串流（用主機目前的位址；名稱可能重複）
            // §HOST-ASLEEP：先確認主機有回應。等待期間清單可能重排、這一格可能被回收，需要的值先抄下來
            var appId = model.appid
            var appName = model.name
            var take = takeover || false
            if (appGrid.streamInChild()) {
                appGrid.launchWhenHostAwake(function() {
                    appGrid.vrLaunchFn(appName, take, wantVr, appId)()
                })
                return
            }

            appGrid.launchWhenHostAwake(function() {
                appGrid.pushStream(appId, take, runningId === appId)
            })
        }

        // §UI-MENU-1201：長按開選單之後放開，ItemDelegate 仍會送一次 clicked；那一次不能當成「啟動遊戲」
        property bool suppressNextClick: false

        onPressed: {
            suppressNextClick = false
        }

        onClicked: {
            if (suppressNextClick) {
                suppressNextClick = false
                console.warn("[VIPLE-UI-MENU] click after long-press ignored app=" + model.name)
                return
            }
            if (appGrid.clickTooSoon("app=" + model.name)) {
                return
            }
            // §VR-UNIFY：Video 不是 host 的 app，點了進影片頁。沒有「正在執行」
            if (model.videoShortcut === true) {
                appGrid.openVideoPage()
                return
            }
            // Only allow clicking on the box art for non-running games.
            // For running games, buttons will appear to resume or quit which
            // will handle starting the game and clicks on the box art will
            // be ignored.
            if (!model.running) {
                launchOrResumeSelectedApp(true)
            }
        }

        // §PERF-1113：右鍵選單用到才建（見下方 appContextMenuLoader），所有開啟點都要走這裡。
        // atCursor：滑鼠／觸控開的出現在游標下；鍵盤／手把開的貼著這一格
        function openContextMenu(atCursor, via) {
            // §VR-UNIFY：Video 不能隱藏、不能設直接啟動、沒有正在執行
            if (model.videoShortcut === true) {
                return
            }
            appContextMenuLoader.active = true
            if (!appContextMenu) {
                return
            }
            appContextMenu.logTag = "app=" + model.name
            appContextMenu.openedVia = via || "unknown"
            appGrid.noteMenuOpened(appContextMenu)
            if (atCursor && appContextMenu.popup) {
                // popup() ensures the menu appears under the mouse cursor
                appContextMenu.popup()
            }
            else {
                // Qt 5.9 doesn't have popup()
                appContextMenu.open()
            }
        }

        // §UI-MENU-1201：長按只留給觸控（頭盔 VR 介面的雷射是模擬滑鼠，維持可以長按）。原本用 ItemDelegate 的
        // pressAndHold，滑鼠左鍵按住約 0.8 秒就會開出右鍵選單、那一下點擊也被吞掉。見 PcView.qml 同一處
        QQ.TapHandler {
            acceptedButtons: Qt.LeftButton
            acceptedDevices: VrLauncher.shellActive ? (QQ.PointerDevice.TouchScreen | QQ.PointerDevice.Mouse)
                                                    : QQ.PointerDevice.TouchScreen
            gesturePolicy: QQ.TapHandler.DragThreshold
            onLongPressed: {
                if (model.videoShortcut === true) {
                    return
                }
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

        Keys.onReturnPressed: {
            if (model.videoShortcut === true) {
                appGrid.openVideoPage()
                return
            }
            // Open the app context menu if activated via the gamepad or keyboard
            // for running games. If the game isn't running, the above onClicked
            // method will handle the launch.
            if (model.running) {
                // This will be keyboard/gamepad driven so use
                // open() instead of popup()
                openContextMenu(false, "return-running")
            }
        }

        Keys.onEnterPressed: {
            if (model.videoShortcut === true) {
                appGrid.openVideoPage()
                return
            }
            // Open the app context menu if activated via the gamepad or keyboard
            // for running games. If the game isn't running, the above onClicked
            // method will handle the launch.
            if (model.running) {
                // This will be keyboard/gamepad driven so use
                // open() instead of popup()
                openContextMenu(false, "enter-running")
            }
        }

        Keys.onMenuPressed: {
            if (model.videoShortcut === true) {
                return
            }
            // This will be keyboard/gamepad driven so use open() instead of popup()
            openContextMenu(false, "menu-key")
        }

        function doQuitGame() {
            quitAppDialog.appName = appModel.getRunningAppName()
            quitAppDialog.segueToStream = false
            quitAppDialog.launchVrAfter = false
            quitAppDialog.open()
        }

        Loader {
            id: appContextMenuLoader
            // §PERF-1113：原本每一格都預先建一份選單（約 140 個物件），多數格子永遠不會開；頭盔 VR 介面沒有
            // incubation controller，asynchronous 等於同步，開頁與捲動都卡在這裡。改成 openContextMenu() 第一次
            // 呼叫時才建。不可加回 asynchronous（active 設好當下 item 就要在），開過就留著、不在關閉時卸載
            active: false
            sourceComponent: NavigableMenu {
                id: appContextMenu
                initiator: appContextMenuLoader.parent
                NavigableMenuItem {
                    text: model.running ? qsTr("Resume Game") : qsTr("Launch Game")
                    onTriggered: launchOrResumeSelectedApp(true)
                }
                NavigableMenuItem {
                    text: qsTr("Quit Game")
                    onTriggered: doQuitGame()
                    visible: model.running
                }
                NavigableMenuItem {
                    checkable: true
                    checked: model.directLaunch
                    text: qsTr("Direct Launch")
                    onTriggered: appModel.setAppDirectLaunch(model.index, !model.directLaunch)
                    enabled: !model.hidden

                    ToolTip.text: qsTr("Launch this app immediately when the host is selected, bypassing the app selection grid.")
                    ToolTip.delay: 1000
                    ToolTip.timeout: 3000
                    ToolTip.visible: hovered
                }
                NavigableMenuItem {
                    checkable: true
                    checked: model.hidden
                    text: qsTr("Hide Game")
                    onTriggered: appModel.setAppHidden(model.index, !model.hidden)
                    enabled: model.hidden || (!model.running && !model.directLaunch)

                    ToolTip.text: qsTr("Hide this game from the app grid. To access hidden games, right-click on the host and choose %1.").arg(qsTr("View All Apps"))
                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                }
            }
        }
    }

    // Editorial empty-state: monospace meta + paper display headline.
    // §APP-FILTER：跟「過濾後沒有」分成兩個畫面，這個是真的沒有（或都被隱藏）
    Column {
        anchors.centerIn: parent
        spacing: 8
        visible: appGrid.count === 0 && appGrid.appModel && appGrid.appModel.totalCount === 0

        Label {
            text: "§ 03 · " + qsTr("LIBRARY") + " / " + qsTr("EMPTY")
            font.family: "IBM Plex Mono"
            font.pointSize: 10
            font.letterSpacing: 1.4
            color: "#D4FF3A"    // vs lime
        }

        Label {
            // 融合清單不再有「切回桌面模式才看得到全部」這句。vrMode 在開過 VR 之後會是真的，
            // 若還拿它切字，空清單會叫人去切一個已經不存在的模式
            text: qsTr("This computer doesn't seem to have any applications or some applications are hidden")
            font.pointSize: 16
            color: "#F2F5E1"    // vs paper
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            width: 420
        }
    }

    // §APP-FILTER：項目還在、只是過濾後一個都沒有
    Column {
        anchors.centerIn: parent
        spacing: 12
        visible: appGrid.count === 0 && appGrid.appModel && appGrid.appModel.totalCount > 0

        Label {
            anchors.horizontalCenter: parent.horizontalCenter
            text: qsTr("No games match")
            font.pointSize: 16
            color: "#F2F5E1"    // vs paper
            horizontalAlignment: Text.AlignHCenter
        }

        Button {
            id: showAllButton
            objectName: "appFilterShowAll"
            anchors.horizontalCenter: parent.horizontalCenter
            implicitHeight: 44
            text: qsTr("Show all")
            onClicked: {
                var hadFocus = activeFocus
                appGrid.showAll()
                if (hadFocus) {
                    appGrid.focusGridCurrentItem()
                }
            }
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            Keys.onUpPressed: appFilterBar.focusCurrentTab()
        }
    }

    NavigableMessageDialog {
        id: quitAppDialog
        property string appName : ""
        property bool segueToStream : false
        property bool launchVrAfter : false   // §VR-LAUNCHER：結束舊 app 後開子行程
        property string nextAppName: ""
        property int nextAppId: 0
        property bool playVr: false           // §VR-UNIFY：結束後用哪一種開。非頭盔的 vrLaunchFn 不看這個
        text:qsTr("Are you sure you want to quit %1? Any unsaved progress will be lost.").arg(appName)
        standardButtons: Dialog.Yes | Dialog.No

        function quitApp() {
            var component = Qt.createComponent("QuitSegue.qml")
            var params = {"appName": appName, "quitRunningAppFn": function() { appModel.quitRunningApp() }}
            if (segueToStream) {
                // Store the session and app name if we're going to stream after
                // successfully quitting the old app.
                // §REVIEW-1215 R051：用 appId 反查目前列號，清單在對話框開啟期間變動也不會開錯或越界
                var nextIdx = appGrid.resolveAppIndexOrWarn(nextAppId)
                if (nextIdx < 0) {
                    return
                }
                params.nextAppName = appModel.nameAt(nextIdx)
                params.nextSession = appModel.createSessionForApp(nextIdx)
            }
            else {
                params.nextAppName = null
                params.nextSession = null
                if (launchVrAfter) {
                    // 位址在這裡讀（結束完成之前）。playVr 是按下時決定的，不要等結束後再問一次
                    params.nextLaunchFn = appGrid.vrLaunchFn(nextAppName, false, playVr, nextAppId)
                }
            }

            stackView.push(component.createObject(stackView, params))
        }

        // §HOST-ASLEEP：主機睡著時 /cancel 也要等 30 秒才失敗，一樣先確認
        onAccepted: appGrid.launchWhenHostAwake(quitApp)
    }

    // §VR-LAUNCHER：這台主機不能開 VR 串流的原因（純 VR 的遊戲）。可選的遊戲不走這裡，改開虛擬螢幕
    NavigableMessageDialog {
        id: vrInfoDialog
        standardButtons: Dialog.Ok
    }

    // §VR-UNIFY：平面跟 VR 都可以的遊戲。B／Esc 取消（手把的 B 會送成 Escape），不寫入上次的選擇。
    // 雷射點按鈕、方向鍵與 A 跟模式對話框同一套：NavigableDialog、KeyNavigation、Return／Enter＝clicked
    NavigableDialog {
        id: playChoiceDialog
        // B／Esc 取消（手把的 B 會送成 Escape）。點外面不關：雷射很容易點到外面
        closePolicy: Popup.CloseOnEscape
        focus: true
        title: qsTr("How do you want to play?")

        property bool quitExisting: true
        property bool takeover: false
        property int appId: 0
        property string appName: ""
        property bool chosen: false

        function choose(playVr) {
            // Return 與 Button 的預設啟動可能各送一次 clicked。只收第一次，避免開兩次
            if (chosen) {
                return
            }
            chosen = true
            var quit = quitExisting
            var take = takeover
            var id = appId
            appModel.setLaunchChoice(id, playVr ? "vr" : "desktop")
            playChoiceDialog.close()
            Qt.callLater(function() {
                appGrid.launchAt(id, quit, take, playVr)
            })
        }

        // 這顆上次關閉時就有焦點的話，forceActiveFocus() 不會重畫焦點框。先放掉再給
        function giveFocus(button) {
            button.focus = false
            button.forceActiveFocus(Qt.TabFocus)
        }

        onOpened: {
            chosen = false
            var choice = appModel.launchChoice(appId)
            if (choice === "desktop") {
                giveFocus(playDesktopButton)
            }
            else {
                giveFocus(playVrButton)
            }
        }

        ColumnLayout {
            spacing: 12

            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: playChoiceDialog.appName
                font.bold: true
            }

            Button {
                id: playVrButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                // 雷射點得到，但不把焦點框從「上次選的那顆」搬走（跟往返時間對話框同一套）
                focusPolicy: Qt.TabFocus
                text: qsTr("Play in VR")
                KeyNavigation.down: playDesktopButton
                KeyNavigation.right: playDesktopButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: playChoiceDialog.choose(true)
            }

            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                text: qsTr("Stream this game to the headset as a VR app")
                font.pointSize: 10
                opacity: 0.8
            }

            Button {
                id: playDesktopButton
                Layout.fillWidth: true
                Layout.maximumWidth: 480
                focusPolicy: Qt.TabFocus
                text: qsTr("Play on virtual screen")
                KeyNavigation.up: playVrButton
                KeyNavigation.left: playVrButton
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: playChoiceDialog.choose(false)
            }

            Label {
                Layout.maximumWidth: 480
                wrapMode: Text.Wrap
                text: qsTr("Show the game on the headset's virtual screen")
                font.pointSize: 10
                opacity: 0.8
            }
        }
    }

    // §M.2: 接管被其他裝置佔用的 session 確認對話框
    NavigableMessageDialog {
        id: takeoverDialog
        property string ownerName: ""
        property string targetAppName: ""
        property int targetAppId: 0
        property bool playVr: false
        text: qsTr("%1 is currently using this host. Do you want to take over the session? Their session will be disconnected.").arg(ownerName)
        standardButtons: Dialog.Yes | Dialog.No

        onAccepted: {
            // §VR-LAUNCHER：子行程帶 --takeover。融合清單把按下時選的 VR／虛擬螢幕一起帶去
            var appId = targetAppId
            if (appGrid.streamInChild()) {
                var appName = targetAppName
                var vr = playVr
                appGrid.launchWhenHostAwake(function() {
                    appGrid.vrLaunchFn(appName, true, vr, appId)()
                })
                return
            }

            // 以 takeover=true 重新呼叫 launch
            appGrid.launchWhenHostAwake(function() {
                appGrid.pushStream(appId, true, false)
            })
        }
    }

    // §REVIEW-1104：Steam 帳號切換失敗或帳號不能切時要有畫面，不能只寫 console
    NavigableMessageDialog {
        id: steamSwitchErrorDialog
        standardButtons: Dialog.Ok
    }

    ScrollBar.vertical: ScrollBar {}

    // ─────────────────────────────────────────────────────────────────────
    // VipleStream H.4 v1.2.108: pinned Steam profile bar + switch overlay.
    //
    // These two Rectangles are direct children of the GridView root.
    // Qt's Flickable parents declared root-level non-delegate children
    // to the Flickable proper (NOT contentItem), so they sit on the
    // viewport and don't scroll with the app grid.  This is the closest
    // thing GridView has to ListView's `headerPositioning: OverlayHeader`.
    // ─────────────────────────────────────────────────────────────────────

    Rectangle {
        id: pinnedSteamBar
        z: 100  // above the grid + scroll bar
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: visible ? 52 : 0
        visible: false
        color: "#1A2300"          // lime_ink
        border.color: "#D4FF3A"   // lime
        border.width: 2
        enabled: !appGrid.steamSwitchInProgress

        Row {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: 32
            anchors.rightMargin: 32
            spacing: 12

            Rectangle {
                width: 10; height: 10; radius: 1
                color: "#D4FF3A"
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: qsTr("STEAM PROFILE")
                font.family: "IBM Plex Mono"
                font.pointSize: 11
                font.bold: true
                font.letterSpacing: 1.8
                color: "#D4FF3A"
                anchors.verticalCenter: parent.verticalCenter
            }

            ComboBox {
                id: steamProfileCombo
                width: 240
                anchors.verticalCenter: parent.verticalCenter
                model: ListModel { id: steamProfileModel }
                textRole: "persona"
                valueRole: "account"
                property bool suppressActivated: false

                // §REVIEW-1215 R051：自訂 contentItem／delegate 不跟 Material 主題配色（深色底上字看不到），維持樣式預設；
                // §REVIEW-1224 S3-6：樣式的選項沒有 textFormat 可設，populate() 填 persona 時先用 HostText.plain() 處理

                onActivated: {
                    if (suppressActivated) return
                    var account = currentValue
                    if (!account) return
                    // §REVIEW-1104：沒存密碼的帳號伺服器會回 409，不要送出切換
                    var profileRow = steamProfileModel.get(currentIndex)
                    if (profileRow && profileRow.switchable === false) {
                        steamSwitchErrorDialog.text = qsTr("This Steam account has no saved password on the host. Sign in on the host once before switching to it.")
                        steamSwitchErrorDialog.open()
                        pinnedSteamBar.populate()
                        return
                    }
                    // §REVIEW-1224 S4-3：log 會被匿名上傳，不印登入帳號
                    console.log("[H.4] switch start")
                    appGrid.steamSwitchInProgress = true
                    // §REVIEW-1104：輪詢還在 GUI 執行緒時，返回會把這一頁拆掉；旗標讓 goBack 直接回來
                    stackView.steamSwitchInProgress = true
                    switchBusyBlocker.forceActiveFocus()
                    var ok = false
                    try {
                        ok = appModel.requestSteamSwitch(account)
                    } finally {
                        appGrid.steamSwitchInProgress = false
                        stackView.steamSwitchInProgress = false
                    }
                    console.log("[H.4] switch result: ok=" + ok
                                + " error=" + appModel.lastSteamSwitchError())
                    if (!ok) {
                        console.warn("[H.4] switch failed:",
                                     appModel.lastSteamSwitchError())
                        // §REVIEW-1104：切換失敗只寫 console，畫面看不出原因
                        steamSwitchErrorDialog.text = appModel.lastSteamSwitchError()
                        steamSwitchErrorDialog.open()
                    }
                    // Re-populate either way: success → reflects new
                    // current; failure → roll back highlight to current.
                    pinnedSteamBar.populate()
                }
            }
        }

        function populate() {
            var peerOK = appModel.peerSupportsSteamProfiles()
            if (!peerOK) {
                pinnedSteamBar.visible = false
                return
            }
            // §REVIEW-1215 R051：已知 refreshSteamProfiles() 是同步 HTTPS（最多約 5 秒），
            // Component.onCompleted 與 onPeerIsVipleChanged 會阻塞 GUI／頭盔 UI 執行緒；
            // 不修的本因：AppModel 不在本輪範圍，非同步 API 需改 C++（背景執行緒＋完成 signal）。
            var ok = appModel.refreshSteamProfiles()
            var n  = appModel.steamProfileCount()
            console.log("[H.4] populate: peerOK=" + peerOK
                        + " refreshOK=" + ok
                        + " profileCount=" + n
                        + " lastError=" + appModel.lastSteamSwitchError())
            steamProfileModel.clear()
            for (var i = 0; i < n; i++) {
                steamProfileModel.append({
                    // 只有顯示用的 persona 經過 plain()；account 會送回主機，維持原值
                    "persona":  HostText.plain(appModel.steamProfilePersona(i)),
                    "account":  appModel.steamProfileAccount(i),
                    "switchable": appModel.steamProfileSwitchable(i)
                })
            }
            var cur = appModel.currentSteamProfileIndex()
            steamProfileCombo.suppressActivated = true
            steamProfileCombo.currentIndex = (cur >= 0) ? cur : 0
            steamProfileCombo.suppressActivated = false
            pinnedSteamBar.visible = (n > 0)
        }

        Component.onCompleted: populate()

        Connections {
            target: appModel
            function onPeerIsVipleChanged() { pinnedSteamBar.populate() }
            // v1.2.119: receive live progress from server-side async
            // task. Drives switchBusyOverlay's progressLabel — gives
            // the user real "Shutting down… / Logging in…" feedback
            // instead of staring at a spinner for 9-90 s.
            function onSteamSwitchProgress(state, message) {
                switchBusyOverlay.progressState   = state
                switchBusyOverlay.progressMessage = message
            }
        }
    }

    // §APP-FILTER：過濾列放在 Steam 帳號列下方，同樣是停在畫面上不跟著捲的直接子項目
    AppFilterBar {
        id: appFilterBar
        z: 100
        anchors.top: pinnedSteamBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        visible: appGrid.appModel ? appGrid.appModel.filterBarVisible === true : false
        appModel: appGrid.appModel

        onTabSelected: function(tab) {
            appGrid.applyFilter(tab, appFilterBar.currentSearchText(), true)
        }
        onSearchCommitted: function(text) {
            appGrid.applyFilter(appGrid.appModel.filterTab, text, true)
        }
        onFocusEntered: appGrid.parkSelection()
        onUpRequested: appGrid.focusToolbarButton()
        onDownRequested: appGrid.focusGridCurrentItem()
    }

    // Busy overlay — covers the entire viewport while a switch is in
    // flight.  Eats clicks (so app tiles can't be launched mid-switch),
    // shows a spinner + status text, and dismisses when
    // steamSwitchInProgress flips back to false.
    Rectangle {
        id: switchBusyOverlay
        z: 200  // above pinnedSteamBar + grid
        anchors.fill: parent
        visible: appGrid.steamSwitchInProgress
        color: "#CC0D0F0B"  // 80 % black on top of the page bg

        // v1.2.119: live progress from server async task.  Initialised
        // empty so the overlay reverts to the static helper text on
        // first open; populated by onSteamSwitchProgress after the
        // first /steamswitch/status reply.
        property string progressState:   ""
        property string progressMessage: ""
        // §REVIEW-1104：建立時 visible 會從預設 true 綁成 false，那次不要把焦點搶走
        property bool switchOverlayTookFocus: false

        // Reset when the overlay closes so a stale state from the last
        // switch doesn't flash on the next open.
        onVisibleChanged: {
            if (visible) {
                // §REVIEW-1104：切換期間遮罩拿走焦點，Escape／返回才不會把這一頁 pop 掉
                switchOverlayTookFocus = true
                switchBusyBlocker.forceActiveFocus()
            } else {
                progressState   = ""
                progressMessage = ""
                // §REVIEW-1104：遮罩收起後把焦點還給遊戲庫，避免看不見的區域繼續吃按鍵
                if (switchOverlayTookFocus) {
                    switchOverlayTookFocus = false
                    appGrid.forceActiveFocus()
                }
            }
        }

        // Eat clicks and Escape / Back. The poll still runs on the GUI thread.
        MouseArea {
            id: switchBusyBlocker
            anchors.fill: parent
            hoverEnabled: true
            onClicked: {/* swallow */}
            // §REVIEW-1104：遮罩原本只吃滑鼠，Escape／手把返回仍會把 AppView pop 掉
            Keys.onEscapePressed: {
                event.accepted = true
            }
            Keys.onBackPressed: {
                event.accepted = true
            }
        }

        Column {
            anchors.centerIn: parent
            spacing: 14

            BusyIndicator {
                // §REVIEW-1215 R051：不修——Material 的 BusyIndicator 停轉就整個透明，頭盔介面會完全沒有進行中的指示
                running: switchBusyOverlay.visible
                anchors.horizontalCenter: parent.horizontalCenter
                width: 56; height: 56
            }
            Text {
                text: qsTr("Switching Steam account…")
                font.family: "IBM Plex Mono"
                font.pointSize: 14
                font.bold: true
                font.letterSpacing: 1.6
                color: "#D4FF3A"
                anchors.horizontalCenter: parent.horizontalCenter
            }
            Text {
                // Live message from server when available, otherwise
                // the static helper text.
                text: switchBusyOverlay.progressMessage.length > 0
                      ? switchBusyOverlay.progressMessage
                      : qsTr("Steam will close and re-login on the host.\nThis can take 60–90 seconds on a typical box.\nIf it stalls longer, check the host — Steam Guard 2FA may be prompting.")
                textFormat: Text.PlainText  // §REVIEW-1213 M8：主機送來的進度訊息
                font.family: "Inter"
                font.pointSize: 11
                color: "#8B8E7E"
                horizontalAlignment: Text.AlignHCenter
                anchors.horizontalCenter: parent.horizontalCenter
            }
            Text {
                visible: switchBusyOverlay.progressState.length > 0
                text: "[" + switchBusyOverlay.progressState + "]"
                textFormat: Text.PlainText  // §REVIEW-1213 M8
                font.family: "IBM Plex Mono"
                font.pointSize: 9
                font.letterSpacing: 1.2
                color: "#5C6052"
                anchors.horizontalCenter: parent.horizontalCenter
            }
        }
    }
}
