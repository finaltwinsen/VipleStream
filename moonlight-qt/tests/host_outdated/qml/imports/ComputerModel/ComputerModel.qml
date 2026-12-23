import QtQuick 2.9

// §HOST-OUTDATED 測試用替身：三台主機——比 app 舊且已配對、比 app 舊但沒配對（名稱帶標籤與佔位符）、版號相同。
// 「舊不舊」的判斷在 C++（backend/hostoutdated.h，另有單元測試），這裡直接給結果
ListModel {
    id: model
    signal pairingCompleted(var error, int token)
    signal connectionTestCompleted(int result, string blockedPorts)

    function add(name, uuid, paired, version, outdated) {
        append({"name": name, "uuid": uuid, "online": true, "paired": paired, "wakeable": true, "statusUnknown": false,
                "serverSupported": true, "busy": false, "isVipleStreamPeer": true, "directLaunchDesktop": false, "details": "",
                "serverVersion": version, "multiLink": false, "certMismatch": false, "hostOutdated": outdated})
    }
    function initialize(cm) {
        add("Old host", "uuid-old", true, "2.1.9", true)
        add("<b>Stranger</b> %1 %3", "uuid-unpaired", false, "", true)
        add("New host", "uuid-new", true, "2.1.10", false)
    }
    function hostState(uuid) {
        var i = indexForUuid(uuid)
        if (i < 0) {
            return {"found": false}
        }
        var h = get(i)
        return {"found": true, "index": i, "managerIndex": i, "name": h.name, "online": h.online, "statusUnknown": false,
                "paired": h.paired, "wakeable": h.wakeable, "certMismatch": false, "serverSupported": true,
                "directLaunchDesktop": h.directLaunchDesktop, "appListCount": 2, "outdated": h.hostOutdated,
                "versionText": h.serverVersion === "" ? "?" : h.serverVersion}
    }
    function managerIndex(i) { return i }
    function indexForUuid(uuid) {
        for (var i = 0; i < count; i++) {
            if (get(i).uuid === uuid) {
                return i
            }
        }
        return -1
    }
    function featuredComputerIndex() { return 0 }
    function nameAt(i) { return get(i).name }
    function wakeComputer(i) {}
    function generatePinString() { return "1234" }
    function pairComputer(i, pin) { return 1 }
}
