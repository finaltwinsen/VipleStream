import QtQuick 2.9
import QtQuick.Controls 2.5
import QtTest 1.2

// 真的 DesktopLaunchSegue.qml（連同它用到的 NavigableDialog.qml、NavigableMessageDialog.qml）
import "../../../app/gui"

// §UI-DESKTOP-MODE：桌面模式的連線畫面。AppModel 是替身（imports/），下一頁由測試的 pageFactory 記下來、換成空白頁，
// 所以這裡驗的是「連線畫面決定下一頁是什麼」：等清單、直接串流、繼續、先結束舊 app、接管、找不到 Desktop、逾時、離線。
// 執行：
//   set QT_QUICK_CONTROLS_STYLE=Material
//   qmltestrunner -platform offscreen -input moonlight-qt\tests\desktop_mode\qml\tst_desktop_launch.qml ^
//                 -import moonlight-qt\tests\desktop_mode\qml\imports
Item {
    id: root
    width: 1280
    height: 800

    // main.qml 的工具列（連線畫面會把它藏起來再放回來）
    Item {
        id: toolBar
    }

    StackView {
        id: stackView
        anchors.fill: parent
        focus: true
    }

    Item {
        id: bottomPage   // 代表主機清單
    }

    Component {
        id: segueComponent
        DesktopLaunchSegue {
        }
    }

    Component {
        id: blankPage
        Item {
            property string pageUrl
            property var pageProps
        }
    }

    property var pages: []
    property var errors: []
    property var toasts: []
    property var offlineHosts: []   // §HOST-ASLEEP：交給主機清單說明「離線、要不要喚醒」的主機

    function pageFactory(url, props) {
        pages.push({"url": url, "props": props})
        return blankPage.createObject(stackView, {"pageUrl": url, "pageProps": props})
    }

    TestCase {
        name: "DesktopLaunchSegue"
        when: windowShown

        property var segue: null

        function init() {
            root.pages = []
            root.errors = []
            root.toasts = []
            root.offlineHosts = []
            stackView.push(bottomPage, {}, StackView.Immediate)
            segue = segueComponent.createObject(stackView, {
                "computerIndex": 0, "hostUuid": "uuid-1", "hostName": "Host",
                "pageFactory": root.pageFactory,
                "showError": function(t) { root.errors.push(t) },
                "showToast": function(p, t) { root.toasts.push(t) },
                "showOffline": function(u) { root.offlineHosts.push(u) }
            })
            verify(segue)
        }

        function cleanup() {
            var b = findButton(/./)
            if (b) {
                keyClick(Qt.Key_Escape)
            }
            tryCompare(stackView, "busy", false, 3000)
            stackView.clear(StackView.Immediate)
            segue = null
            wait(50)
        }

        function findVisual(item, accept) {
            if (!item) {
                return null
            }
            if (accept(item)) {
                return item
            }
            for (var i = 0; i < item.children.length; i++) {
                var found = findVisual(item.children[i], accept)
                if (found) {
                    return found
                }
            }
            return null
        }

        function findButton(pattern) {
            return findVisual(root.Overlay.overlay, function(item) {
                return item.visible && item.text !== undefined && item.clicked !== undefined
                        && item.flat !== undefined && pattern.test(item.text)
            })
        }

        function start() {
            stackView.push(segue, {}, StackView.Immediate)
            tryVerify(function() { return segue.appModel !== null }, 2000, "AppModel not created")
            compare(segue.appModel.initializeCalls, 1)
        }

        function addApp(name, id, source) {
            segue.appModel.append({"name": name, "appid": id, "source": source || ""})
        }

        function test_1_waits_for_the_app_list_then_streams_desktop() {
            start()
            var model = segue.appModel
            // 清單是空的：停在連線畫面，顯示「載入應用程式清單」，沒有建任何下一頁
            tryCompare(segue, "stageText", "Loading app list...", 2000)
            wait(600)
            compare(root.pages.length, 0)
            addApp("Steam Big Picture", 2)
            addApp("Desktop", 1)
            tryVerify(function() { return root.pages.length === 1 }, 2000, "no next page")
            compare(root.pages[0].url, "StreamSegue.qml")
            compare(root.pages[0].props.appName, "Desktop")
            compare(root.pages[0].props.isResume, false)
            compare(root.pages[0].props.session.takeover, false)
            tryCompare(stackView, "currentItem", stackView.get(1), 2000)
            compare(stackView.currentItem.pageUrl, "StreamSegue.qml")
            compare(stackView.depth, 2)   // 主機清單＋串流，中間沒有 App 清單
        }

        function test_2_resumes_when_desktop_is_already_running() {
            start()
            segue.appModel.runningAppId = 1
            segue.appModel.ownedByCaller = true
            addApp("Desktop", 1)
            tryVerify(function() { return root.pages.length === 1 }, 2000)
            compare(root.pages[0].url, "StreamSegue.qml")
            compare(root.pages[0].props.isResume, true)
        }

        function test_3_other_app_running_quit_then_stream() {
            start()
            segue.appModel.runningAppId = 7
            segue.appModel.runningAppName = "Some Game"
            segue.appModel.ownedByCaller = true
            addApp("Some Game", 7, "steam")
            addApp("Desktop", 1)
            var model = segue.appModel
            var quit = null
            tryVerify(function() { quit = findButton(/^Quit Some Game/); return quit !== null }, 3000, "no quit button")
            verify(findButton(/^Resume Some Game/))
            compare(root.pages.length, 0)
            wait(300)
            mouseClick(quit)
            tryVerify(function() { return root.pages.length === 1 }, 2000)
            compare(root.pages[0].url, "QuitSegue.qml")
            compare(root.pages[0].props.nextAppName, "Desktop")
            root.pages[0].props.quitRunningAppFn()
            compare(model.quitCalls, 1)
        }

        function test_4_other_app_running_resume_it() {
            start()
            segue.appModel.runningAppId = 7
            segue.appModel.runningAppName = "Some Game"
            segue.appModel.ownedByCaller = true
            addApp("Some Game", 7, "steam")
            addApp("Desktop", 1)
            var resume = null
            tryVerify(function() { resume = findButton(/^Resume Some Game/); return resume !== null }, 3000)
            wait(300)
            mouseClick(resume)
            tryVerify(function() { return root.pages.length === 1 }, 2000)
            compare(root.pages[0].url, "StreamSegue.qml")
            compare(root.pages[0].props.appName, "Some Game")
            compare(root.pages[0].props.isResume, true)
        }

        function test_5_other_app_running_cancel_goes_back() {
            start()
            segue.appModel.runningAppId = 7
            segue.appModel.runningAppName = "Some Game"
            segue.appModel.ownedByCaller = true
            addApp("Some Game", 7, "steam")
            addApp("Desktop", 1)
            tryVerify(function() { return findButton(/^Quit Some Game/) !== null }, 3000)
            wait(300)
            keyClick(Qt.Key_Escape)
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.pages.length, 0)
        }

        function test_6_takeover_declined_goes_back() {
            start()
            segue.appModel.runningAppId = 7
            segue.appModel.runningAppName = "Some Game"
            segue.appModel.ownerUuid = "other-device"
            segue.appModel.ownerName = "Other PC"
            addApp("Desktop", 1)
            var no = null
            tryVerify(function() { no = findButton(/^(No|否)$/); return no !== null }, 3000, "no takeover dialog")
            wait(300)
            mouseClick(no)
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.pages.length, 0)
        }

        function test_7_takeover_accepted_streams_desktop_with_takeover() {
            start()
            segue.appModel.runningAppId = 7
            segue.appModel.ownerUuid = "other-device"
            segue.appModel.ownerName = "Other PC"
            addApp("Desktop", 1)
            var model = segue.appModel
            var yes = null
            tryVerify(function() { yes = findButton(/^(Yes|是)$/); return yes !== null }, 3000)
            wait(300)
            mouseClick(yes)
            tryVerify(function() { return root.pages.length === 1 }, 2000)
            compare(root.pages[0].url, "StreamSegue.qml")
            compare(root.pages[0].props.session.takeover, true)
        }

        function test_8_no_desktop_falls_back_to_the_app_list() {
            start()
            addApp("Steam Big Picture", 2)
            tryVerify(function() { return root.pages.length === 1 }, 2000)
            compare(root.pages[0].url, "AppView.qml")
            compare(root.pages[0].props.showGames, true)
            compare(root.toasts.length, 1)
        }

        function test_9_host_offline_goes_back_and_offers_to_wake() {
            start()
            wait(300)
            segue.appModel.computerLost(true)
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.offlineHosts, ["uuid-1"])
            compare(root.errors.length, 0)
            compare(root.pages.length, 0)
        }

        function test_9b_unpaired_is_not_called_offline() {
            start()
            wait(300)
            segue.appModel.computerLost(false)
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.offlineHosts.length, 0)
            compare(root.errors, ["Host is no longer paired with this device."])
        }

        function test_9c_streams_only_after_the_host_answers() {
            start()
            segue.appModel.hostCheckNeeded = true
            var model = segue.appModel
            addApp("Desktop", 1)
            tryCompare(model, "hostChecks", 1, 2000)
            wait(200)
            compare(root.pages.length, 0)
            // 等待期間清單重排：要照 app id 開，不是照當時的列號
            model.insert(0, {"name": "Other", "appid": 5, "source": ""})
            model.hostCheckFinished(1, true)
            compare(root.pages.length, 1)
            compare(root.pages[0].props.appName, "Desktop")
        }

        function test_9d_no_answer_before_launch_offers_to_wake() {
            start()
            segue.appModel.hostCheckNeeded = true
            var model = segue.appModel
            addApp("Desktop", 1)
            tryCompare(model, "hostChecks", 1, 2000)
            // 真的 AppModel 會先把主機標成離線（computerLost），再發結果
            model.computerLost(true)
            model.hostCheckFinished(1, false)
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.offlineHosts, ["uuid-1"])
            compare(root.pages.length, 0)
        }

        function test_a_cancel_button_ignores_the_double_click_then_works() {
            start()
            var cancel = findVisual(segue, function(item) { return item.text === "Cancel" && item.clicked !== undefined })
            verify(cancel)
            mouseClick(cancel)                 // 雙擊間隔內：不算
            wait(100)
            compare(stackView.depth, 2)
            wait(Qt.styleHints.mouseDoubleClickInterval)
            mouseClick(cancel)
            tryCompare(stackView, "depth", 1, 2000)
        }

        function test_z_app_list_timeout_shows_error() {
            start()
            // 20 秒內都沒有清單
            tryVerify(function() { return root.errors.length === 1 }, 25000, "no timeout error")
            tryCompare(stackView, "depth", 1, 2000)
            compare(root.pages.length, 0)
        }
    }
}
