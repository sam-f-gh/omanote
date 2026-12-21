import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A small modal question with up to three answers. Every opening ends in
// exactly one of accepted, discarded or cancelled (Cancel, Esc, click outside).
Popup {
    id: dialog
    property string title
    property string message
    property string acceptText: qsTr("Save")
    property string discardText: ""
    property bool destructive: false
    signal accepted()
    signal discarded()
    signal cancelled()

    property bool answered: false
    onAboutToShow: answered = false
    onAboutToHide: if (!answered) cancelled()

    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 22
    width: Math.min(420, (parent ? parent.width : 420) - 32)
    Overlay.modal: Rectangle { color: Qt.alpha("#000000", 0.45) }
    background: Pill {}

    contentItem: ColumnLayout {
        spacing: 10
        Label {
            text: dialog.title
            textFormat: Text.PlainText // It can hold a file name.
            color: theme.foreground
            font.pixelSize: 17
            font.weight: Font.DemiBold
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
        }
        Label {
            text: dialog.message
            textFormat: Text.PlainText
            color: theme.muted
            font.pixelSize: 13
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Flow {
            Layout.fillWidth: true
            Layout.topMargin: 10
            layoutDirection: Qt.RightToLeft
            spacing: 8
            TextButton {
                text: dialog.acceptText
                primary: true
                destructive: dialog.destructive
                onClicked: { dialog.answered = true; dialog.close(); dialog.accepted() }
            }
            TextButton {
                visible: dialog.discardText.length > 0
                text: dialog.discardText
                onClicked: { dialog.answered = true; dialog.close(); dialog.discarded() }
            }
            TextButton {
                text: qsTr("Cancel")
                onClicked: dialog.close()
            }
        }
    }
}
