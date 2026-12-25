import QtQuick
import QtQuick.Layouts
import Pdisp 1.0

Page {
    id: page
    title: "Devices"
    property string removing: ""
    property string removingName: ""
    // the paired device that is streaming right now (the state names the device the way it named itself)
    function sessionOf(d) { var a = Backend.state.sessions ? Backend.state.sessions : []; for (var i = 0; i < a.length; i++) if (a[i].connected && a[i].device === d.name) return a[i]; return null }
    function isConnected(d) { return sessionOf(d) !== null }

    headerRight: MIconButton { iconName: "refresh"; fallback: "↻"; tip: "Refresh"; enabled: Backend.connected; onClicked: Backend.refreshDevices() }

    // what the pairing or connection that this PC started is doing (docs/protocol.md 2.3b)
    MCard {
        visible: Backend.connected && !!Backend.state.initiate
        tone: "high"
        padding: Theme.s4
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.s3
            MIcon { name: "sync"; size: 22; color: Theme.fgSurfaceVariant }
            MText { Layout.fillWidth: true; text: Backend.state.initiate || ""; kind: "body"; scale: "m"; wrapMode: Text.Wrap }
        }
    }

    // devices that announced themselves on the network: this PC can start a pairing or a connection with them
    MText { visible: Backend.connected && Backend.nearby.length > 0; text: "Nearby"; kind: "title"; scale: "m"; color: Theme.primary }
    Repeater {
        model: Backend.nearby
        delegate: MCard {
            tone: "normal"
            padding: Theme.s4
            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.s4
                Rectangle { implicitWidth: 48; implicitHeight: 48; radius: 16; color: Theme.secondaryContainer
                    MIcon { anchors.centerIn: parent; name: "tablet_android"; size: 26; color: Theme.fgSecondaryContainer } }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0
                    MText { Layout.fillWidth: true; text: modelData.name; kind: "title"; scale: "m"; elide: Text.ElideRight; wrapMode: Text.NoWrap }
                    MText { Layout.fillWidth: true; text: modelData.address + (modelData.paired ? "  ·  paired" : "  ·  not paired"); kind: "label"; scale: "m"; color: Theme.fgSurfaceVariant; elide: Text.ElideRight; wrapMode: Text.NoWrap }
                }
                MButton { visible: !modelData.paired; text: "Pair"; kind: "tonal"; enabled: !Backend.state.initiate; onClicked: Backend.pairDevice(modelData.address) }
                MButton { visible: modelData.paired; text: "Connect"; kind: "filled"; enabled: !Backend.state.initiate && !page.isConnected(modelData); onClicked: Backend.connectDevice(modelData.address) }
            }
        }
    }

    MText {
        visible: Backend.connected && Backend.devices.length > 0
        Layout.fillWidth: true
        color: Theme.fgSurfaceVariant
        text: "Paired devices. Each connection is still asked of you, every time."
    }
    MText {
        visible: !Backend.connected
        Layout.fillWidth: true
        color: Theme.fgSurfaceVariant
        text: "The list comes from the daemon, which is not running."
    }

    MCard {
        visible: Backend.connected && Backend.devices.length === 0
        tone: "high"
        padding: Theme.s5
        ColumnLayout {
            Layout.fillWidth: true
            spacing: Theme.s3
            Rectangle { Layout.alignment: Qt.AlignHCenter; implicitWidth: 72; implicitHeight: 72; radius: 24; color: Theme.secondaryContainer
                MIcon { anchors.centerIn: parent; name: "tablet_android"; size: 36; color: Theme.fgSecondaryContainer } }
            MText { Layout.fillWidth: true; text: "No device yet"; kind: "title"; scale: "l"; horizontalAlignment: Text.AlignHCenter }
            MText { Layout.fillWidth: true; color: Theme.fgSurfaceVariant; horizontalAlignment: Text.AlignHCenter
                text: "A phone or tablet pairs once: its app's Pair button, or Pair on a device listed under Nearby, then a window asks you to compare the code. Paired devices show up here." }
        }
    }

    Repeater {
        model: Backend.devices
        delegate: MCard {
            tone: "normal"
            padding: Theme.s4
            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.s4
                Rectangle { implicitWidth: 48; implicitHeight: 48; radius: 16; color: Theme.primaryContainer
                    MIcon { anchors.centerIn: parent; name: "tablet_android"; size: 26; color: Theme.fgPrimaryContainer } }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0
                    MText { Layout.fillWidth: true; text: modelData.name; kind: "title"; scale: "m"; elide: Text.ElideRight; wrapMode: Text.NoWrap }
                    MText { visible: page.isConnected(modelData); text: "Connected"; kind: "label"; scale: "m"; color: Theme.primary }
                    MText { Layout.fillWidth: true; text: modelData.fingerprint; font.family: "monospace"; kind: "label"; scale: "m"; color: Theme.fgSurfaceVariant; elide: Text.ElideRight; wrapMode: Text.NoWrap }
                }
                MButton { visible: page.isConnected(modelData); text: "Disconnect"; kind: "tonal"; onClicked: Backend.disconnectDevice(page.sessionOf(modelData).id) }
                MIconButton { iconName: "delete"; fallback: "✕"; kind: "error"; tip: "Forget"
                    onClicked: { page.removing = modelData.fingerprint; page.removingName = modelData.name; confirm.open() } }
            }
        }
    }

    MDialog {
        id: confirm
        headline: "Forget this device?"
        iconName: "delete"
        MText { Layout.fillWidth: true; color: Theme.fgSurfaceVariant; horizontalAlignment: Text.AlignHCenter
            text: "“" + page.removingName + "” will have to be paired again before it can connect. If it is connected now, it is disconnected and told to forget this PC too." }
        buttons: [
            MButton { text: "Cancel"; kind: "text"; onClicked: confirm.close() },
            MButton { text: "Forget"; kind: "error"; onClicked: { Backend.removeDevice(page.removing); confirm.close() } }
        ]
    }
}
