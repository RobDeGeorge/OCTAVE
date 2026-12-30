// Blink.qml
//
// Blinks `target` for as long as something goes on (the recording dots,
// a warning):
//     Rectangle { id: dot; App.Blink { target: dot; running: recording && page.visible } }
// A Timer on purpose. While any animation runs, even in a pause, the whole
// window is drawn at the screen's rate, and a trip is recorded for the
// whole drive.
import QtQuick

Timer {
    property Item target
    property real low: 0.3
    interval: 700
    repeat: true
    onTriggered: if (target) target.opacity = target.opacity < 1 ? 1 : low
    onRunningChanged: if (!running && target) target.opacity = 1
}
