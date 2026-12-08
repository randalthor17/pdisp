import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Pdisp 1.0

// A device asks something of this PC, and the answer is needed every time: to PAIR (the one-time trust step; the same code is on its screen) or to CONNECT
// (start a session; it is paired already, so there is no code).
MDialog {
    id: dlg
    readonly property var req: Backend.pairing
    readonly property bool wanted: req.id !== undefined
    readonly property bool connecting: req.kind === "connect"
    readonly property int total: connecting ? 30 : 90
    property int left: 90
    headline: (connecting ? "Connect “" : "Pair “") + (req.name || "") + "”?"
    iconName: "devices"
    closePolicy: Popup.NoAutoClose

    onWantedChanged: { if (wanted) { left = total; open() } else close() }
    Timer { running: dlg.visible; interval: 1000; repeat: true; onTriggered: dlg.left = Math.max(0, dlg.left - 1) }

    MText {
        Layout.fillWidth: true
        text: dlg.connecting ? "This device is paired and asks to use this PC as a second monitor now."
                             : "It wants to pair with this PC, to use it as a second monitor. Pair it only if the code below is the same as on its screen."
        color: Theme.fgSurfaceVariant
        horizontalAlignment: Text.AlignHCenter
    }
    Rectangle {
        visible: !dlg.connecting
        Layout.alignment: Qt.AlignHCenter
        implicitWidth: codeText.implicitWidth + 48
        implicitHeight: 72
        radius: Theme.radiusL
        color: Theme.primaryContainer
        MText {
            id: codeText
            anchors.centerIn: parent
            text: dlg.req.code ? dlg.req.code.substring(0, 3) + " " + dlg.req.code.substring(3) : ""
            font.family: "monospace"
            font.pixelSize: 40
            font.letterSpacing: 4
            color: Theme.fgPrimaryContainer
            wrapMode: Text.NoWrap
        }
    }
    MText { Layout.alignment: Qt.AlignHCenter; text: dlg.req.fingerprint || ""; font.family: "monospace"; kind: "label"; scale: "m"; color: Theme.fgSurfaceVariant; wrapMode: Text.NoWrap }
    ColumnLayout {
        Layout.fillWidth: true
        spacing: 4
        Rectangle { // a linear progress bar: the time left to answer
            Layout.fillWidth: true; implicitHeight: 4; radius: 2; color: Theme.surfaceContainerHighest
            Rectangle { width: parent.width * dlg.left / dlg.total; height: 4; radius: 2; color: Theme.primary; Behavior on width { NumberAnimation { duration: 900 } } }
        }
        MText { text: "No answer in " + dlg.left + " s refuses it."; kind: "label"; scale: "m"; color: Theme.fgSurfaceVariant }
    }

    // a pairing is for good (Pair); a connection is this one session (Connect): the same row, the buttons that fit are shown
    buttons: [
        MButton { text: "Refuse"; kind: "text"; onClicked: Backend.answerPairing(dlg.req.id, "deny") },
        MButton { visible: dlg.connecting; text: "Connect"; kind: "filled"; iconName: "check"; onClicked: Backend.answerPairing(dlg.req.id, "once") },
        MButton { visible: !dlg.connecting; text: "Pair"; kind: "filled"; iconName: "check"; onClicked: Backend.answerPairing(dlg.req.id, "always") }
    ]
}
