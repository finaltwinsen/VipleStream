import QtQuick 2.9

// QML 測試用的 AppModel 替身（真的是 C++：app/gui/appmodel.h）。只做 AppView.qml 會用到的部分；
// 主機與 app 的狀態由測試直接改下面的屬性。
ListModel {
    // ---- 測試設定的狀態 ----
    property int runningAppId: 0
    property string runningAppName: ""
    property string ownerUuid: ""
    property string ownerName: ""
    property string localUuid: "this-device"
    property string vrReason: ""
    // vrLaunchTarget() 回傳的內容（跟真的一樣三個欄位）
    property var target: ({"address": "host.example:47989", "host": "host.example", "port": 47989})

    // ---- 給測試看的紀錄 ----
    property int targetReads: 0
    property int quitCalls: 0

    // §APP-FILTER：過濾狀態。項目只有 2 個，過濾列不會出現（filterBarVisible 是假）
    property string filterTab: "all"
    property string filterText: ""
    property var filterTabs: ["all"]
    property bool filterBarVisible: false
    property int shownCount: 2
    property int totalCount: 2
    property bool filterActive: false
    property bool vrAvailable: false
    property var filterCalls: []

    signal filterChanged()
    signal computerLost(bool offline)
    signal peerIsVipleChanged()
    signal steamSwitchProgress(string state, string message)
    // §HOST-ASLEEP：checkHostResponding() 的結果。這支替身回 0（不必確認、直接開），所以不會發出來
    signal hostCheckFinished(int token, bool responding)

    function initialize(computerManager, computerIndex, showHiddenGames, vrOnly) {
        // §VR-UNIFY：測試的 VrLauncher.available 是真的，AppView 會走融合清單。
        // vrKind 必須是 only，否則會先跳「怎麼玩」或改呼叫 launchDesktop，既有的 launch() 斷言會失敗。
        // 後面多的參數（unified、video）這支替身不看；playerAvailable 是假，所以也不會多 Video 磚。
        append({"name": "Beat Saber", "running": false, "boxart": "", "hidden": false, "appid": 11,
                "directLaunch": false, "isAppCollectorGame": false, "vrKind": "only", "videoShortcut": false, "isVr": true})
        append({"name": "Half-Life: Alyx", "running": false, "boxart": "", "hidden": false, "appid": 12,
                "directLaunch": false, "isAppCollectorGame": false, "vrKind": "only", "videoShortcut": false, "isVr": true})
    }

    function setFilter(tab, text) {
        filterTab = tab
        filterText = text
        filterActive = tab !== "all" || text !== ""
        filterCalls = filterCalls.concat([[tab, text]])
        filterChanged()
    }
    function clearFilter() { setFilter("all", "") }
    function applyRememberedTab() {}

    function launchChoice(appId) { return "" }
    function setLaunchChoice(appId, choice) {}
    function noteRunningMode(appId, vr) {}
    function notedRunningMode(appId) { return -1 }

    function hostUuid() { return "host-uuid" }
    function hostLostState() { return 0 }
    function checkHostResponding() { return 0 }
    function indexForAppId(appId) {
        for (var i = 0; i < count; i++) {
            if (get(i).appid === appId) {
                return i
            }
        }
        return -1
    }

    function appIdAt(index) { return (index >= 0 && index < count) ? get(index).appid : 0 }

    function vrLaunchTarget() {
        targetReads++
        return target
    }

    function vrUnavailableReason() { return vrReason }
    function getRunningAppId() { return runningAppId }
    function getRunningAppName() { return runningAppName }
    function getSessionOwnerUuid() { return ownerUuid }
    function getSessionOwnerName() { return ownerName }
    // 接管測試會進到這個判斷。回 false＝不是這台裝置開的，對話框才會出現
    function isSessionOwnedByCaller() { return false }
    function getLocalUniqueId() { return localUuid }
    function getDirectLaunchAppIndex() { return -1 }
    function featuredAppIndex() { return count > 0 ? 0 : -1 }
    function nameAt(index) { return (index >= 0 && index < count) ? get(index).name : "" }
    function createSessionForApp(appIndex, takeover) { return null }
    function quitRunningApp() { quitCalls++ }
    function setAppHidden(appIndex, hidden) {}
    function setAppDirectLaunch(appIndex, directLaunch) {}

    function peerSupportsSteamProfiles() { return false }
    function refreshSteamProfiles() { return false }
    function steamProfileCount() { return 0 }
    function steamProfilePersona(index) { return "" }
    function steamProfileAccount(index) { return "" }
    function steamProfileSwitchable(index) { return false }
    function currentSteamProfileIndex() { return -1 }
    function requestSteamSwitch(accountName) { return false }
    function lastSteamSwitchError() { return "" }
}
