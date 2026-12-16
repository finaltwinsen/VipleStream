pragma Singleton
import QtQuick 2.9

QtObject {
    // DV_BOLD 在這裡是 undefined，版面走 Safe
    property int designVariant: 0
    property bool enableMdns: true
    property bool autoWakeOnLan: false
    function save() {}
    function uiLocaleName() { return "en" }
}
