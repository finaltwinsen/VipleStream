pragma Singleton
import QtQuick 2.9

// 頭盔的 VR 介面：融合清單、串流開子行程
QtObject {
    property bool available: true
    property string blockedReason: ""
    property bool vrMode: false
    property bool running: false
    property bool shellActive: true
    property bool playerAvailable: true
    property bool browserAvailable: false
    property bool mediaWebAvailable: false
    property int devVideoTab: -1
    property string devVideoUrl: ""
    property int devVideoGrabSec: 0
    property string devVideoGrabPath: ""
    property int devVideoPlaySec: 0
    property string devVideoHost: ""
    property string devVideoDir: ""
    property var launched: []

    function setVrMode(on) { vrMode = on; return true }
    function launchDesktop(address, app, takeover) { launched = launched.concat([app]); return true }
    function launch(address, host, port, app, takeover) { launched = launched.concat([app]); return true }
    function launchPlayer(source, format, title, audio) { return true }
}
