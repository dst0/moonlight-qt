import QtQuick 2.9
import QtQuick.Controls 2.5

import SdlGamepadKeyNavigation 1.0
import SystemProperties 1.0

// https://stackoverflow.com/questions/45029968/how-do-i-set-the-combobox-width-to-fit-the-largest-item
ComboBox {
    id: combo
    property int textWidth
    property int desiredWidth : leftPadding + textWidth + indicator.width + rightPadding
    property int maximumWidth : parent.width
    property string enabledRole: ""
    property int lastEnabledIndex: 0

    implicitWidth: desiredWidth < maximumWidth ? desiredWidth : maximumWidth

    TextMetrics {
        id: popupMetrics
    }

    TextMetrics {
        id: textMetrics
    }

    function itemDataAt(idx) {
        if (!model || idx < 0 || idx >= count) {
            return null
        }
        if (typeof model.get === "function") {
            return model.get(idx)
        }
        if (model.length !== undefined) {
            return model[idx]
        }
        return null
    }

    function isIndexEnabled(idx) {
        if (idx < 0 || idx >= count) {
            return false
        }
        if (enabledRole === "") {
            return true
        }
        var item = itemDataAt(idx)
        if (item !== null && item !== undefined && typeof item === "object" && item[enabledRole] !== undefined) {
            return !!item[enabledRole]
        }
        return true
    }

    function firstEnabledIndex() {
        for (var i = 0; i < count; i++) {
            if (isIndexEnabled(i)) {
                return i
            }
        }
        return -1
    }

    function lastSelectableIndex() {
        for (var i = count - 1; i >= 0; i--) {
            if (isIndexEnabled(i)) {
                return i
            }
        }
        return -1
    }

    function stepEnabled(delta) {
        if (count <= 0) {
            return
        }
        var idx = currentIndex + delta
        while (idx >= 0 && idx < count) {
            if (isIndexEnabled(idx)) {
                currentIndex = idx
                activated(idx)
                return
            }
            idx += delta
        }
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

    // Items can be host-supplied (GPU adapter names). A Label renders AutoText, so markup in a
    // name would be parsed (and "<img src=x>" crashes Qt Quick); the item label is plain text.
    // The closed combo box shows displayText in a TextField, which never interprets markup.
    delegate: ItemDelegate {
        id: comboItemDelegate
        width: combo.popup.width
        text: combo.textAt(index)
        font: combo.font
        highlighted: combo.highlightedIndex === index
        enabled: combo.isIndexEnabled(index)
        opacity: enabled ? 1.0 : 0.45

        contentItem: Label {
            text: comboItemDelegate.text
            textFormat: Text.PlainText
            font: comboItemDelegate.font
            color: !comboItemDelegate.enabled
                   ? ((typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#888888")
                   : (comboItemDelegate.highlighted && typeof window !== "undefined" && window.theme
                      ? window.theme.accent
                      : ((typeof window !== "undefined" && window.theme) ? window.theme.textPrimary : "#1f2328"))
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
        }

        background: Rectangle {
            implicitHeight: 34
            color: comboItemDelegate.highlighted && comboItemDelegate.enabled && typeof window !== "undefined" && window.theme
                   ? window.theme.bgHover
                   : "transparent"
        }
    }

    onCurrentIndexChanged: {
        if (currentIndex >= 0 && isIndexEnabled(currentIndex)) {
            lastEnabledIndex = currentIndex
        }
    }

    // We call this every time the options change (and init)
    // so we can adjust the combo box width here too
    onActivated: function(idx) {
        var targetIdx = (idx !== undefined) ? idx : currentIndex
        if (!isIndexEnabled(targetIdx)) {
            var fallbackIdx = isIndexEnabled(lastEnabledIndex) ? lastEnabledIndex : firstEnabledIndex()
            if (fallbackIdx >= 0) {
                currentIndex = fallbackIdx
            }
            return
        }
        lastEnabledIndex = targetIdx
        recalculateWidth()
    }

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

    Keys.onReturnPressed: function(event) {
        if (popup.visible && highlightedIndex >= 0 && !isIndexEnabled(highlightedIndex)) {
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onEnterPressed: function(event) {
        if (popup.visible && highlightedIndex >= 0 && !isIndexEnabled(highlightedIndex)) {
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onSpacePressed: function(event) {
        if (popup.visible && highlightedIndex >= 0 && !isIndexEnabled(highlightedIndex)) {
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onReleased: function(event) {
        if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) &&
            popup.visible && highlightedIndex >= 0 && !isIndexEnabled(highlightedIndex)) {
            event.accepted = true
        }
    }

    Keys.onLeftPressed: function(event) {
        if (!popup.visible) {
            stepEnabled(-1)
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onRightPressed: function(event) {
        if (!popup.visible) {
            stepEnabled(1)
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onPressed: function(event) {
        if (!popup.visible) {
            if (event.key === Qt.Key_Home) {
                var firstIdx = firstEnabledIndex()
                if (firstIdx >= 0) {
                    currentIndex = firstIdx
                    activated(firstIdx)
                }
                event.accepted = true
            } else if (event.key === Qt.Key_End) {
                var lastIdx = lastSelectableIndex()
                if (lastIdx >= 0) {
                    currentIndex = lastIdx
                    activated(lastIdx)
                }
                event.accepted = true
            }
        }
    }

    Keys.onUpPressed: function(event) {
        if (!popup.visible) {
            stepEnabled(-1)
            event.accepted = true
        } else {
            event.accepted = false
        }
    }

    Keys.onDownPressed: function(event) {
        if (!popup.visible) {
            stepEnabled(1)
            event.accepted = true
        } else {
            event.accepted = false
        }
    }
}
