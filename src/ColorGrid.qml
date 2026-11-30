import QtQuick
import QtQuick.Controls

// A compact grid of ink colors, all legible on white paper.
Popup {
    id: popup
    signal picked(string color)

    function openFor(item) {
        // Opens below the horizontal shelf, centered on the button.
        open()
        const p = item.mapToItem(parent, item.width / 2, item.height + 14)
        x = p.x - width / 2
        y = p.y
    }

    padding: 10
    modal: false
    focus: true
    background: Pill {}

    readonly property var swatches: [
        "#18181c", "#4a4a52", "#8a8a94", "#ffffff", "#7a4a1f", "#b5651d",
        "#d22f2f", "#e8590c", "#f59f00", "#ffd60a", "#94d82d", "#16804a",
        "#0ca678", "#15aabf", "#5ec8ff", "#1f4fd1", "#4c3bd6", "#7b3fc4",
        "#ae3ec9", "#e64980", "#ff8ac2", "#ffa94d", "#7ee36b", "#a5d8ff"
    ]

    // Built only while shown, so the window starts without it.
    contentItem: Loader {
        active: popup.visible
        sourceComponent: Grid {
            columns: 6
            spacing: 6
            Repeater {
                model: popup.swatches
                AbstractButton {
                    id: cell
                    required property string modelData
                    width: 36; height: 36
                    focusPolicy: Qt.NoFocus
                    onClicked: { popup.picked(modelData); popup.close() }
                    background: Rectangle {
                        radius: 18
                        color: cell.modelData
                        border.width: cell.hovered ? 2 : 1
                        border.color: cell.hovered ? theme.accent : Qt.alpha(theme.foreground, 0.25)
                    }
                }
            }
        }
    }
}
