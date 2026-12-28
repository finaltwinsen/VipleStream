import QtQuick 2.9

// §REVIEW-1224 S3-6 測試用的 AppModel 替身（真的是 C++：app/gui/appmodel.h）：AppView.qml 與 DesktopLaunchSegue.qml
// 會用到的部分。名稱與 Steam 帳號由測試直接改下面的屬性；其他型別沿用 host_asleep 的替身。
ListModel {
    // createModel() 的 initialize() 會照這份內容填，測試在建頁面之前先改 HostNames
    property int runningAppId: HostNames.runningAppId
    property string runningAppName: HostNames.runningAppName

    // §APP-FILTER：過濾狀態（項目只有 2 個，過濾列 filterBarVisible 是假）
    property string filterTab: "all"
    property string filterText: ""
    property var filterTabs: ["all"]
    property bool filterBarVisible: false
    property int shownCount: 2
    property int totalCount: 2
    property bool filterActive: false
    property bool vrAvailable: false

    signal filterChanged()
    signal computerLost(bool offline)
    signal hostCheckFinished(int token, bool responding)
    signal peerIsVipleChanged()
    signal steamSwitchProgress(string state, string message)

    function initialize(cm, index, showHidden, vrOnly, unified, video) {
        append({"name": "Desktop", "appid": 1, "source": "", "running": false, "boxart": "", "hidden": false,
                "directLaunch": false, "appCollectorGame": false, "isVr": false, "vrKind": "flat", "videoShortcut": false})
        append({"name": HostNames.runningAppName, "appid": 2, "source": "steam", "running": false, "boxart": "", "hidden": false,
                "directLaunch": false, "appCollectorGame": false, "isVr": false, "vrKind": "flat", "videoShortcut": false})
    }
    function setFilter(tab, text) {
        filterTab = tab
        filterText = text
        filterActive = tab !== "all" || text !== ""
        filterChanged()
    }
    function clearFilter() { setFilter("all", "") }
    function applyRememberedTab() {}
    function appCount() { return count }
    function nameAt(i) { return i >= 0 && i < count ? get(i).name : "" }
    function appIdAt(i) { return i >= 0 && i < count ? get(i).appid : 0 }
    function desktopAppIndex() { return count > 0 ? 0 : -1 }
    function featuredAppIndex() { return 0 }
    function getDirectLaunchAppIndex() { return -1 }
    function indexForAppId(id) {
        for (var i = 0; i < count; i++) {
            if (get(i).appid === id) {
                return i
            }
        }
        return -1
    }
    function hostUuid() { return "uuid-1" }
    function hostLostState() { return 0 }
    function checkHostResponding() { return 0 }
    function vrUnavailableReason() { return "" }
    function getRunningAppId() { return runningAppId }
    function getRunningAppName() { return runningAppName }
    function getSessionOwnerUuid() { return "" }
    function getSessionOwnerName() { return "" }
    function isSessionOwnedByCaller() { return true }
    function getLocalUniqueId() { return "" }
    function noteRunningMode(id, vr) {}
    function notedRunningMode(id) { return -1 }

    function peerSupportsSteamProfiles() { return HostNames.steamProfiles.length > 0 }
    function refreshSteamProfiles() { return true }
    function steamProfileCount() { return HostNames.steamProfiles.length }
    function steamProfilePersona(i) { return HostNames.steamProfiles[i].persona }
    function steamProfileAccount(i) { return HostNames.steamProfiles[i].account }
    function steamProfileSwitchable(i) { return true }
    function currentSteamProfileIndex() { return 0 }
    function lastSteamSwitchError() { return "" }
    function requestSteamSwitch(account) {
        HostNames.switchedTo = HostNames.switchedTo.concat([account])
        return true
    }
}
