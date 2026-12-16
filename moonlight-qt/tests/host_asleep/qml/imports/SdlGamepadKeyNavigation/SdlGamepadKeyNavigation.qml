pragma Singleton
import QtQuick 2.9

QtObject {
    signal scrollRequested(real pages)
    function getConnectedGamepads() { return 0 }
    function setScrollMode(on) {}
    function setUiNavMode(on) {}
}
