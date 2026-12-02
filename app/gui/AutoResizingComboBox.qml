import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Controls.Material 2.2

import SdlGamepadKeyNavigation 1.0
import SystemProperties 1.0

// https://stackoverflow.com/questions/45029968/how-do-i-set-the-combobox-width-to-fit-the-largest-item
ComboBox {
    id: control

    property int textWidth
    property int desiredWidth : leftPadding + textWidth + indicator.width + rightPadding
    property int maximumWidth : parent.width

    implicitWidth: desiredWidth < maximumWidth ? desiredWidth : maximumWidth

    // Items can be host-supplied (GPU adapter names). The style's MenuItem label renders
    // AutoText, so markup in a name would be parsed (and "<img src=x>" crashes Qt Quick). This is
    // the Material default delegate with a plain-text label. The closed combo box shows
    // displayText in a TextField, which never interprets markup.
    delegate: MenuItem {
        id: plainTextItem
        required property var model
        required property int index

        width: ListView.view ? ListView.view.width : implicitWidth
        text: model[control.textRole]
        Material.foreground: control.currentIndex === index ? ListView.view.contentItem.Material.accent : ListView.view.contentItem.Material.foreground
        highlighted: control.highlightedIndex === index
        hoverEnabled: control.hoverEnabled

        contentItem: Text {
            text: plainTextItem.text
            textFormat: Text.PlainText
            font: plainTextItem.font
            color: plainTextItem.enabled ? plainTextItem.Material.foreground : plainTextItem.Material.hintTextColor
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
        }
    }

    TextMetrics {
        id: popupMetrics
    }

    TextMetrics {
        id: textMetrics
    }

    function recalculateWidth() {
        textMetrics.font = font
        popupMetrics.font = popup.font
        textWidth = 0
        for (var i = 0; i < count; i++){
            textMetrics.text = textAt(i)
            popupMetrics.text = textAt(i)
            textWidth = Math.max(textMetrics.width, textWidth)
            textWidth = Math.max(popupMetrics.width, textWidth)
        }
    }

    // We call this every time the options change (and init)
    // so we can adjust the combo box width here too
    onActivated: recalculateWidth()

    popup.onAboutToShow: {
        // Switch to normal navigation for combo boxes
        SdlGamepadKeyNavigation.setUiNavMode(false)

        // Allow popup list to expand past a capped button width so long GPU names never truncate
        var maxPopupWidth = (typeof window !== "undefined" && window.width) ? Math.min(560, window.width - 32) : 560
        popup.width = Math.max(width, Math.min(desiredWidth + 24, maxPopupWidth))

        // Match the active Light/Dark surface palette instead of hardcoding dark grey
        if (popup.background) {
            if (typeof window !== "undefined" && window.theme) {
                popup.background.color = window.theme.bgSurface
                if (popup.background.border !== undefined) {
                    popup.background.border.color = window.theme.border
                    popup.background.border.width = 1
                }
            }
            else if (SystemProperties.usesMaterial3Theme) {
                popup.background.color = "#ffffff"
            }
        }
    }

    popup.onAboutToHide: {
        SdlGamepadKeyNavigation.setUiNavMode(true)
    }

    Keys.onLeftPressed: {
        decrementCurrentIndex()
    }

    Keys.onRightPressed: {
        incrementCurrentIndex()
    }
}
