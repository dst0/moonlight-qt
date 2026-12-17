import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.2
import QtQuick.Window 2.2

import StreamingPreferences 1.0
import ShortcutConflictsController 1.0
import ComputerManager 1.0
import SdlGamepadKeyNavigation 1.0
import SystemProperties 1.0

Flickable {
    id: settingsPage
    objectName: qsTr("Global Settings")

    signal languageChanged()

    readonly property int perPcOverridesRev: StreamingPreferences.perPcOverridesRevision
    readonly property bool hasPerPcLossyOverrides: perPcOverridesRev >= 0 && StreamingPreferences.hasAnyPerPcLossyOverride()
    property bool lossyDefaultsUserToggled: false
    property bool lossyDefaultsManualExpanded: false
    readonly property bool showLossyDefaultsInLossless: lossyDefaultsUserToggled
                                                        ? lossyDefaultsManualExpanded
                                                        : hasPerPcLossyOverrides
    readonly property bool fullscreenOverridesSessionWindows: SystemProperties.rendererAlwaysFullScreen ||
                                                              StreamingPreferences.windowMode === StreamingPreferences.WM_FULLSCREEN ||
                                                              StreamingPreferences.uiDisplayMode === StreamingPreferences.UI_FULLSCREEN

    function toggleLossyDefaultsDisclosure() {
        var next = !showLossyDefaultsInLossless
        lossyDefaultsManualExpanded = next
        lossyDefaultsUserToggled = true
    }

    function perPcCount(category) {
        var rev = perPcOverridesRev
        return rev >= 0 ? StreamingPreferences.perPcOverrideCount(category) : 0
    }

    function perPcBadgeText(category) {
        var count = perPcCount(category)
        return count > 0 ? qsTr("Overridden on %1 paired PC(s) in PC Settings").arg(count) : ""
    }

    boundsBehavior: Flickable.OvershootBounds

    contentWidth: settingsColumn1.width > settingsColumn2.width ? settingsColumn1.width : settingsColumn2.width
    contentHeight: settingsColumn1.height > settingsColumn2.height ? settingsColumn1.height : settingsColumn2.height

    ScrollBar.vertical: ScrollBar {
        anchors {
            left: parent.right
            leftMargin: -10
        }
    }

    function isChildOfFlickable(item) {
        while (item) {
            if (item.parent === contentItem) {
                return true
            }

            item = item.parent
        }
        return false
    }

    NumberAnimation on contentY {
        id: autoScrollAnimation
        duration: 100
    }

    Window.onActiveFocusItemChanged: {
        var item = Window.activeFocusItem
        if (item) {
            // Ignore non-child elements like the toolbar buttons
            if (!isChildOfFlickable(item)) {
                return
            }

            // Map the focus item's position into our content item's coordinate space
            var pos = item.mapToItem(contentItem, 0, 0)

            // Ensure some extra space is visible around the element we're scrolling to
            var scrollMargin = height > 100 ? 50 : 0

            if (pos.y - scrollMargin < contentY) {
                autoScrollAnimation.from = contentY
                autoScrollAnimation.to = Math.max(pos.y - scrollMargin, 0)
                autoScrollAnimation.start()
            }
            else if (pos.y + item.height + scrollMargin > contentY + height) {
                autoScrollAnimation.from = contentY
                autoScrollAnimation.to = Math.min(pos.y + item.height + scrollMargin - height, contentHeight - height)
                autoScrollAnimation.start()
            }
        }
    }

    StackView.onActivated: {
        // This enables Tab and BackTab based navigation rather than arrow keys.
        // It is required to shift focus between controls on the settings page.
        SdlGamepadKeyNavigation.setUiNavMode(true)

        // Highlight the first item if a gamepad is connected
        if (SdlGamepadKeyNavigation.getConnectedGamepads() > 0) {
            resolutionComboBox.forceActiveFocus(Qt.TabFocus)
        }
    }

    StackView.onDeactivating: {
        SdlGamepadKeyNavigation.setUiNavMode(false)
        adaptiveHintHoverTimer.stop()
        adaptiveHintButton.pinned = false
        adaptiveHintToolTip.close()

        // Save the prefs so the Session can observe the changes
        StreamingPreferences.save()
    }

    Component.onDestruction: {
        // Also save preferences on destruction, since we won't get a
        // deactivating callback if the user just closes Moonlight
        StreamingPreferences.save()
    }

    Column {
        padding: 10
        id: settingsColumn1
        width: settingsPage.width / 2
        spacing: 15

        SettingsGroupBox {
            id: basicSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Basic Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: resFPStitle
                    text: qsTr("Resolution and FPS")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    id: resFPSdesc
                    text: qsTr("Setting values too high for your PC or network connection may cause lag, stuttering, or errors.")
                    font.pointSize: 9
                    wrapMode: Text.Wrap
                }

                Row {
                    spacing: 5
                    width: parent.width

                    AutoResizingComboBox {
                        property int lastIndexValue

                        function addDetectedResolution(friendlyNamePrefix, rect) {
                            var evenWidth = rect.width - (rect.width % 2)
                            var evenHeight = rect.height - (rect.height % 2)
                            if (evenWidth < 2 || evenHeight < 2) {
                                return
                            }

                            var indexToAdd = 0
                            for (var j = 0; j < resolutionComboBox.count; j++) {
                                var existing_width = parseInt(resolutionListModel.get(j).video_width);
                                var existing_height = parseInt(resolutionListModel.get(j).video_height);

                                if (evenWidth === existing_width && evenHeight === existing_height) {
                                    // Duplicate entry, skip
                                    indexToAdd = -1
                                    break
                                }
                                else if (evenWidth * evenHeight > existing_width * existing_height) {
                                    // Candidate entrypoint after this entry
                                    indexToAdd = j + 1
                                }
                            }

                            // Insert this display's resolution if it's not a duplicate
                            if (indexToAdd >= 0) {
                                resolutionListModel.insert(indexToAdd,
                                                           {
                                                               "text": friendlyNamePrefix+" ("+evenWidth+"x"+evenHeight+")",
                                                               "video_width": ""+evenWidth,
                                                               "video_height": ""+evenHeight,
                                                               "is_custom": false
                                                           })
                            }
                        }

                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            // Refresh display data before using it to build the list
                            SystemProperties.refreshDisplays()

                            // Add native and safe area resolutions for all attached displays
                            var done = false
                            for (var displayIndex = 0; !done; displayIndex++) {
                                var screenRect = SystemProperties.getNativeResolution(displayIndex);
                                var safeAreaRect = SystemProperties.getSafeAreaResolution(displayIndex);

                                if (screenRect.width === 0) {
                                    // Exceeded max count of displays
                                    done = true
                                    break
                                }

                                addDetectedResolution(qsTr("Native"), screenRect)
                                addDetectedResolution(qsTr("Native (Excluding Notch)"), safeAreaRect)
                            }

                            // Prune resolutions that are over the decoder's maximum
                            var max_pixels = SystemProperties.maximumResolution.width * SystemProperties.maximumResolution.height;
                            if (max_pixels > 0) {
                                for (var j = 0; j < resolutionComboBox.count; j++) {
                                    var existing_width = parseInt(resolutionListModel.get(j).video_width);
                                    var existing_height = parseInt(resolutionListModel.get(j).video_height);

                                    if (existing_width * existing_height > max_pixels) {
                                        resolutionListModel.remove(j)
                                        j--
                                    }
                                }
                            }

                            // load the saved width/height (normalized to even), and iterate through the ComboBox until a match is found
                            // and set it to that index.
                            var saved_width = Math.max(2, StreamingPreferences.width - (StreamingPreferences.width % 2))
                            var saved_height = Math.max(2, StreamingPreferences.height - (StreamingPreferences.height % 2))
                            if (StreamingPreferences.width !== saved_width) {
                                StreamingPreferences.width = saved_width
                            }
                            if (StreamingPreferences.height !== saved_height) {
                                StreamingPreferences.height = saved_height
                            }
                            var index_set = false
                            for (var i = 0; i < resolutionListModel.count; i++) {
                                var el_width = parseInt(resolutionListModel.get(i).video_width);
                                var el_height = parseInt(resolutionListModel.get(i).video_height);

                                if (saved_width === el_width && saved_height === el_height) {
                                    currentIndex = i
                                    index_set = true
                                    break
                                }
                            }

                            if (!index_set) {
                                // We did not find a match. This must be a custom resolution.
                                resolutionListModel.append({
                                                               "text": qsTr("Custom")+" ("+StreamingPreferences.width+"x"+StreamingPreferences.height+")",
                                                               "video_width": ""+StreamingPreferences.width,
                                                               "video_height": ""+StreamingPreferences.height,
                                                               "is_custom": true
                                                           })
                                currentIndex = resolutionListModel.count - 1
                            }
                            else {
                                resolutionListModel.append({
                                                               "text": qsTr("Custom"),
                                                               "video_width": "",
                                                               "video_height": "",
                                                               "is_custom": true
                                                           })
                            }

                            // Since we don't call activate() here, we need to trigger
                            // width calculation manually
                            recalculateWidth()

                            lastIndexValue = currentIndex
                        }

                        id: resolutionComboBox
                        enabled: !(StreamingPreferences.enableLosslessMode &&
                                   !StreamingPreferences.matchHostResolution &&
                                   !settingsPage.hasPerPcLossyOverrides &&
                                   settingsPage.perPcCount("hostResolution") === 0)
                        opacity: enabled ? 1.0 : 0.45
                        maximumWidth: parent.width / 2
                        textRole: "text"
                        model: ListModel {
                            id: resolutionListModel
                            // Other elements may be added at runtime
                            // based on attached display resolution
                            ListElement {
                                text: qsTr("720p")
                                video_width: "1280"
                                video_height: "720"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("1080p")
                                video_width: "1920"
                                video_height: "1080"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("1440p")
                                video_width: "2560"
                                video_height: "1440"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("4K")
                                video_width: "3840"
                                video_height: "2160"
                                is_custom: false
                            }
                        }

                        function updateBitrateForSelection() {
                            var selectedWidth = parseInt(resolutionListModel.get(currentIndex).video_width)
                            var selectedHeight = parseInt(resolutionListModel.get(currentIndex).video_height)

                            // Only modify the bitrate if the values actually changed
                            if (StreamingPreferences.width !== selectedWidth || StreamingPreferences.height !== selectedHeight) {
                                StreamingPreferences.width = selectedWidth
                                StreamingPreferences.height = selectedHeight

                                if (StreamingPreferences.autoAdjustBitrate) {
                                    StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                              StreamingPreferences.height,
                                                                                                              StreamingPreferences.fps,
                                                                                                              StreamingPreferences.enableYUV444);
                                    slider.value = StreamingPreferences.bitrateKbps
                                }
                            }

                            lastIndexValue = currentIndex
                        }

                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated : {
                            if (resolutionListModel.get(currentIndex).is_custom) {
                                customResolutionDialog.open()
                            }
                            else {
                                updateBitrateForSelection()
                            }
                        }

                        NavigableDialog {
                            id: customResolutionDialog
                            standardButtons: Dialog.Ok | Dialog.Cancel
                            onOpened: {
                                // Force keyboard focus on the textbox so keyboard navigation works
                                widthField.forceActiveFocus()

                                // standardButton() was added in Qt 5.10, so we must check for it first
                                if (customResolutionDialog.standardButton) {
                                    customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                }
                            }

                            onClosed: {
                                widthField.clear()
                                heightField.clear()
                            }

                            onRejected: {
                                resolutionComboBox.currentIndex = resolutionComboBox.lastIndexValue
                            }

                            function parsedDimensions() {
                                var wStr = widthField.text ? widthField.text : widthField.placeholderText
                                var hStr = heightField.text ? heightField.text : heightField.placeholderText
                                if (!wStr || !hStr || !/^\d+$/.test(wStr) || !/^\d+$/.test(hStr)) {
                                    return null
                                }
                                return { w: parseInt(wStr, 10), h: parseInt(hStr, 10) }
                            }

                            function validationHintText(wText, wPlaceholder, hText, hPlaceholder) {
                                var wStr = wText ? wText : wPlaceholder
                                var hStr = hText ? hText : hPlaceholder
                                if (!wStr || !hStr) {
                                    return qsTr("Video encoders and host display modes require even dimensions between 640x480 and 7680x4320.")
                                }
                                if (!/^\d+$/.test(wStr) || !/^\d+$/.test(hStr)) {
                                    return qsTr("Enter an even width between 640 and 7680 and an even height between 480 and 4320.")
                                }
                                var wVal = parseInt(wStr, 10)
                                var hVal = parseInt(hStr, 10)
                                if (wVal < 640 || wVal > 7680 || hVal < 480 || hVal > 4320) {
                                    return qsTr("Enter an even width between 640 and 7680 and an even height between 480 and 4320.")
                                }
                                if ((wVal % 2) !== 0 || (hVal % 2) !== 0) {
                                    return qsTr("Width and height must be even numbers (for example, %1x%2). Video encoders and host display modes require even dimensions between 640x480 and 7680x4320.")
                                        .arg(wVal - (wVal % 2))
                                        .arg(hVal - (hVal % 2))
                                }
                                return qsTr("Video encoders and host display modes require even dimensions between 640x480 and 7680x4320.")
                            }

                            function isInputValid() {
                                var dims = parsedDimensions()
                                if (!dims) {
                                    return false
                                }
                                return dims.w >= 640 && dims.w <= 7680 && (dims.w % 2) === 0 &&
                                       dims.h >= 480 && dims.h <= 4320 && (dims.h % 2) === 0
                            }

                            onAccepted: {
                                // Reject if there's invalid input
                                if (!isInputValid()) {
                                    reject()
                                    return
                                }

                                var dims = parsedDimensions()
                                var width = "" + dims.w
                                var height = "" + dims.h

                                // Find and update the custom entry
                                for (var i = 0; i < resolutionListModel.count; i++) {
                                    if (resolutionListModel.get(i).is_custom) {
                                        resolutionListModel.setProperty(i, "video_width", width)
                                        resolutionListModel.setProperty(i, "video_height", height)
                                        resolutionListModel.setProperty(i, "text", qsTr("Custom") + " (" + width + "x" + height + ")")

                                        // Now update the bitrate using the custom resolution
                                        resolutionComboBox.currentIndex = i
                                        resolutionComboBox.updateBitrateForSelection()

                                        // Update the combobox width too
                                        resolutionComboBox.recalculateWidth()
                                        break
                                    }
                                }
                            }

                            ColumnLayout {
                                Label {
                                    text: qsTr("Custom resolutions are not officially supported by GeForce Experience, so it will not set your host display resolution. You will need to set it manually while in game.") + "\n\n" +
                                          qsTr("Resolutions that are not supported by your client or host PC may cause streaming errors.") + "\n"
                                    wrapMode: Label.WordWrap
                                    Layout.maximumWidth: 300
                                }

                                Label {
                                    text: qsTr("Enter a custom resolution:")
                                    font.bold: true
                                }

                                RowLayout {
                                    TextField {
                                        id: widthField
                                        maximumLength: 4
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: resolutionListModel.get(resolutionComboBox.currentIndex).video_width
                                        validator: IntValidator{bottom:640; top:7680}
                                        focus: true

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customResolutionDialog.standardButton) {
                                                customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            if (customResolutionDialog.isInputValid()) {
                                                customResolutionDialog.accept()
                                            }
                                        }

                                        Keys.onEnterPressed: {
                                            if (customResolutionDialog.isInputValid()) {
                                                customResolutionDialog.accept()
                                            }
                                        }
                                    }

                                    Label {
                                        text: "x"
                                        font.bold: true
                                    }

                                    TextField {
                                        id: heightField
                                        maximumLength: 4
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: resolutionListModel.get(resolutionComboBox.currentIndex).video_height
                                        validator: IntValidator{bottom:480; top:4320}

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customResolutionDialog.standardButton) {
                                                customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            if (customResolutionDialog.isInputValid()) {
                                                customResolutionDialog.accept()
                                            }
                                        }

                                        Keys.onEnterPressed: {
                                            if (customResolutionDialog.isInputValid()) {
                                                customResolutionDialog.accept()
                                            }
                                        }
                                    }
                                }

                                Label {
                                    id: customResHintLabel
                                    property int langRev: 0
                                    Connections {
                                        target: settingsPage
                                        function onLanguageChanged() { customResHintLabel.langRev += 1 }
                                    }
                                    textFormat: Text.PlainText
                                    text: customResHintLabel.langRev >= 0
                                          ? customResolutionDialog.validationHintText(widthField.text,
                                                                                      widthField.placeholderText,
                                                                                      heightField.text,
                                                                                      heightField.placeholderText)
                                          : ""
                                    wrapMode: Label.WordWrap
                                    font.pointSize: 9
                                    color: ((widthField.text !== "" || heightField.text !== "") && !customResolutionDialog.isInputValid())
                                           ? window.theme.warningText
                                           : window.theme.textSecondary
                                    Layout.maximumWidth: 300
                                }
                            }
                        }
                    }

                    AutoResizingComboBox {
                        property int lastIndexValue

                        function updateBitrateForSelection() {
                            // Only modify the bitrate if the values actually changed
                            var selectedFps = parseInt(model.get(fpsComboBox.currentIndex).video_fps)
                            if (StreamingPreferences.fps !== selectedFps) {
                                StreamingPreferences.fps = selectedFps

                                if (StreamingPreferences.autoAdjustBitrate) {
                                    StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                              StreamingPreferences.height,
                                                                                                              StreamingPreferences.fps,
                                                                                                              StreamingPreferences.enableYUV444);
                                    slider.value = StreamingPreferences.bitrateKbps
                                }
                            }

                            lastIndexValue = currentIndex
                        }

                        NavigableDialog {
                            function isInputValid() {
                                var fStr = fpsField.text ? fpsField.text : fpsField.placeholderText
                                if (!fStr || !/^\d+$/.test(fStr)) {
                                    return false
                                }
                                var val = parseInt(fStr, 10)
                                return val >= 24 && val <= 240
                            }

                            id: customFpsDialog
                            standardButtons: Dialog.Ok | Dialog.Cancel
                            onOpened: {
                                // Force keyboard focus on the textbox so keyboard navigation works
                                fpsField.forceActiveFocus()

                                // standardButton() was added in Qt 5.10, so we must check for it first
                                if (customFpsDialog.standardButton) {
                                    customFpsDialog.standardButton(Dialog.Ok).enabled = customFpsDialog.isInputValid()
                                }
                            }

                            onClosed: {
                                fpsField.clear()
                            }

                            onRejected: {
                                fpsComboBox.currentIndex = fpsComboBox.lastIndexValue
                            }

                            onAccepted: {
                                // Reject if there's invalid input
                                if (!isInputValid()) {
                                    reject()
                                    return
                                }

                                var fps = "" + parseInt(fpsField.text ? fpsField.text : fpsField.placeholderText, 10)

                                // Find and update the custom entry
                                for (var i = 0; i < fpsListModel.count; i++) {
                                    if (fpsListModel.get(i).is_custom) {
                                        fpsListModel.setProperty(i, "video_fps", fps)
                                        fpsListModel.setProperty(i, "text", qsTr("Custom (%1 FPS)").arg(fps))

                                        // Now update the bitrate using the custom resolution
                                        fpsComboBox.currentIndex = i
                                        fpsComboBox.updateBitrateForSelection()

                                        // Update the combobox width too
                                        fpsComboBox.recalculateWidth()
                                        break
                                    }
                                }
                            }

                            ColumnLayout {
                                Label {
                                    text: qsTr("Enter a custom frame rate:")
                                    font.bold: true
                                }

                                RowLayout {
                                    TextField {
                                        id: fpsField
                                        maximumLength: 3
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: fpsListModel.get(fpsComboBox.currentIndex).video_fps
                                        validator: IntValidator{bottom:24; top:240}
                                        focus: true

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customFpsDialog.standardButton) {
                                                customFpsDialog.standardButton(Dialog.Ok).enabled = customFpsDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            if (customFpsDialog.isInputValid()) {
                                                customFpsDialog.accept()
                                            }
                                        }

                                        Keys.onEnterPressed: {
                                            if (customFpsDialog.isInputValid()) {
                                                customFpsDialog.accept()
                                            }
                                        }
                                    }
                                }

                                Label {
                                    textFormat: Text.PlainText
                                    text: qsTr("Supported range: 24–240 FPS.")
                                    wrapMode: Label.WordWrap
                                    font.pointSize: 9
                                    color: (fpsField.text !== "" && !customFpsDialog.isInputValid())
                                           ? window.theme.warningText
                                           : window.theme.textSecondary
                                    Layout.maximumWidth: 260
                                }
                            }
                        }

                        function addRefreshRateOrdered(fpsListModel, refreshRate, description, custom) {
                            var indexToAdd = 0
                            for (var j = 0; j < fpsListModel.count; j++) {
                                var existing_fps = parseInt(fpsListModel.get(j).video_fps);

                                if (refreshRate === existing_fps || (custom && fpsListModel.get(j).is_custom)) {
                                    // Duplicate entry, skip
                                    indexToAdd = -1
                                    break
                                }
                                else if (refreshRate > existing_fps) {
                                    // Candidate entrypoint after this entry
                                    indexToAdd = j + 1
                                }
                            }

                            // Insert this frame rate if it's not a duplicate
                            if (indexToAdd >= 0) {
                                // Custom values always go at the end of the list
                                if (custom) {
                                    indexToAdd = fpsListModel.count
                                }

                                fpsListModel.insert(indexToAdd,
                                                    {
                                                        "text": description,
                                                        "video_fps": ""+refreshRate,
                                                        "is_custom": custom
                                                    })
                            }

                            return indexToAdd
                        }

                        function reinitialize() {
                            // Add native refresh rate for all attached displays
                            var done = false
                            for (var displayIndex = 0; !done; displayIndex++) {
                                var refreshRate = SystemProperties.getRefreshRate(displayIndex);
                                if (refreshRate === 0) {
                                    // Exceeded max count of displays
                                    done = true
                                    break
                                }

                                addRefreshRateOrdered(fpsListModel, refreshRate, qsTr("%1 FPS").arg(refreshRate), false)
                            }

                            var saved_fps = StreamingPreferences.fps
                            var found = false
                            for (var i = 0; i < model.count; i++) {
                                var el_fps = parseInt(model.get(i).video_fps);

                                // Look for a matching frame rate
                                if (saved_fps === el_fps) {
                                    currentIndex = i
                                    found = true
                                    break
                                }
                            }

                            // If we didn't find one, add a custom frame rate for the current value
                            if (!found) {
                                currentIndex = addRefreshRateOrdered(model, saved_fps, qsTr("Custom (%1 FPS)").arg(saved_fps), true)
                            }
                            else {
                                addRefreshRateOrdered(model, "", qsTr("Custom"), true)
                            }

                            recalculateWidth()

                            lastIndexValue = currentIndex
                        }

                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            reinitialize()
                            languageChanged.connect(reinitialize)
                        }

                        model: ListModel {
                            id: fpsListModel
                            // Other elements may be added at runtime
                            ListElement {
                                text: qsTr("30 FPS")
                                video_fps: "30"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("60 FPS")
                                video_fps: "60"
                                is_custom: false
                            }
                        }

                        id: fpsComboBox
                        maximumWidth: parent.width / 2
                        textRole: "text"
                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated : {
                            if (model.get(currentIndex).is_custom) {
                                customFpsDialog.open()
                            }
                            else {
                                updateBitrateForSelection()
                            }
                        }
                    }
                }

                Label {
                    width: parent.width
                    visible: !resolutionComboBox.enabled
                    textFormat: Text.PlainText
                    text: qsTr("Resolution is overridden by the host's desktop resolution while Bit-Exact Lossless is active and Host resolution matching is Off. Enable Host resolution matching below to switch the host to a chosen resolution.")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    text: qsTr("Host resolution matching")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    id: hostResolutionModeComboBox
                    textRole: "text"
                    hoverEnabled: true

                    function buildModel() {
                        return [
                            { text: qsTr("Off (Keep host resolution)"), val: StreamingPreferences.HRM_OFF },
                            { text: qsTr("Match while streaming (Keep after)"), val: StreamingPreferences.HRM_MATCH_KEEP },
                            { text: qsTr("Match & revert on disconnect"), val: StreamingPreferences.HRM_MATCH_REVERT }
                        ]
                    }

                    function syncIndex() {
                        var current = StreamingPreferences.hostResolutionMode()
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    Connections {
                        target: StreamingPreferences
                        function onMatchHostResolutionChanged() { hostResolutionModeComboBox.syncIndex() }
                        function onRevertHostResolutionChanged() { hostResolutionModeComboBox.syncIndex() }
                    }

                    onActivated: {
                        StreamingPreferences.setHostResolutionMode(model[currentIndex].val)
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Optionally switches the host desktop resolution and refresh rate to match your stream on launch, and optionally restores it on disconnect (when supported by Sunshine).")
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("hostResolution") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("hostResolution")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                RowLayout {
                    width: parent.width
                    spacing: 6

                    Label {
                        text: qsTr("Video mode")
                        font.pointSize: 12
                        wrapMode: Text.Wrap
                    }

                    Rectangle {
                        id: adaptiveHintButton
                        visible: SystemProperties.isDarwin
                        Layout.alignment: Qt.AlignVCenter
                        width: 18
                        height: 18
                        radius: 9
                        color: adaptiveHintMouse.containsMouse || pinned ? window.theme.accentHoverBg : "transparent"
                        border.width: 1
                        border.color: adaptiveHintMouse.containsMouse || pinned ? window.theme.accent : window.theme.textSecondary

                        property bool pinned: false

                        Label {
                            anchors.centerIn: parent
                            text: "i"
                            color: adaptiveHintMouse.containsMouse || adaptiveHintButton.pinned ? window.theme.accent : window.theme.textSecondary
                            font.bold: true
                            font.pointSize: 9
                        }

                        Timer {
                            id: adaptiveHintHoverTimer
                            interval: 150
                            onTriggered: {
                                if (adaptiveHintMouse.containsMouse && !adaptiveHintToolTip.opened) {
                                    adaptiveHintToolTip.open()
                                }
                            }
                        }

                        MouseArea {
                            id: adaptiveHintMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onEntered: {
                                if (!adaptiveHintButton.pinned) {
                                    adaptiveHintHoverTimer.restart()
                                }
                            }
                            onExited: {
                                adaptiveHintHoverTimer.stop()
                                if (!adaptiveHintButton.pinned) {
                                    adaptiveHintToolTip.close()
                                }
                            }
                            onClicked: {
                                adaptiveHintHoverTimer.stop()
                                if (adaptiveHintButton.pinned) {
                                    adaptiveHintButton.pinned = false
                                    adaptiveHintToolTip.close()
                                } else {
                                    adaptiveHintButton.pinned = true
                                    adaptiveHintToolTip.open()
                                }
                            }
                        }

                        Text {
                            id: adaptiveHintTextHelper
                            visible: false
                            font: adaptiveHintToolTip.font
                            textFormat: Text.PlainText
                            text: adaptiveHintToolTip.text
                        }

                        StyledToolTip {
                            id: adaptiveHintToolTip
                            parent: adaptiveHintButton
                            timeout: -1
                            closePolicy: adaptiveHintButton.pinned
                                         ? (Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent)
                                         : Popup.NoAutoClose
                            contentWidth: Math.min(adaptiveHintTextHelper.width, 380)
                            text: qsTr("For fast 4:2:0 motion with lossless RGB text in IDEs/desktops, select \"Adaptive Lossless Text\" per PC: click the gear icon on a paired PC card (or Right-Click -> PC Settings...) before connecting.")
                            onClosed: adaptiveHintButton.pinned = false
                        }
                    }

                    Item {
                        Layout.fillWidth: true
                    }
                }

                AutoResizingComboBox {
                    id: videoModeComboBox
                    textRole: "text"
                    enabledRole: "itemEnabled"
                    hoverEnabled: true

                    function buildModel() {
                        var hdrSupported = SystemProperties.supportsHdr
                        var curMode = StreamingPreferences.videoMode()
                        return [
                            { text: qsTr("Standard (YUV 4:2:0 SDR)"), val: StreamingPreferences.VM_STANDARD, itemEnabled: true },
                            { text: qsTr("YUV 4:4:4 (Sharp Text / Desktop)"), val: StreamingPreferences.VM_YUV444, itemEnabled: true },
                            {
                                text: hdrSupported ? qsTr("HDR (10-bit)") : qsTr("HDR (10-bit — Unsupported on this PC)"),
                                val: StreamingPreferences.VM_HDR,
                                itemEnabled: hdrSupported || curMode === StreamingPreferences.VM_HDR
                            },
                            {
                                text: hdrSupported ? qsTr("HDR + YUV 4:4:4 (10-bit Native)") : qsTr("HDR + YUV 4:4:4 (Unsupported on this PC)"),
                                val: StreamingPreferences.VM_HDR_YUV444,
                                itemEnabled: hdrSupported || curMode === StreamingPreferences.VM_HDR_YUV444
                            },
                            { text: qsTr("Bit-Exact Lossless (RGB24 — SDLL v1)"), val: StreamingPreferences.VM_LOSSLESS, itemEnabled: true }
                        ]
                    }

                    function syncIndex() {
                        var current = StreamingPreferences.videoMode()
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    Connections {
                        target: StreamingPreferences
                        function onEnableLosslessModeChanged() { videoModeComboBox.reinitialize() }
                        function onEnableHdrChanged() { videoModeComboBox.reinitialize() }
                        function onEnableYUV444Changed() { videoModeComboBox.reinitialize() }
                    }

                    onActivated: function(idx) {
                        var targetIdx = (idx !== undefined) ? idx : currentIndex
                        if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                            return
                        }
                        var prevYuv444 = StreamingPreferences.enableYUV444
                        StreamingPreferences.setVideoMode(model[currentIndex].val)
                        if (StreamingPreferences.enableYUV444 !== prevYuv444 && StreamingPreferences.autoAdjustBitrate) {
                            StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                      StreamingPreferences.height,
                                                                                                      StreamingPreferences.fps,
                                                                                                      StreamingPreferences.enableYUV444)
                            slider.value = StreamingPreferences.bitrateKbps
                        }
                    }
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("videoMode") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("videoMode")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                InlineNoticeBanner {
                    id: videoModeBanner
                    width: parent.width

                    readonly property bool isLossless: StreamingPreferences.enableLosslessMode
                    readonly property bool isHdr: !isLossless && StreamingPreferences.enableHdr
                    readonly property bool isYuv444: !isLossless && StreamingPreferences.enableYUV444
                    readonly property bool h264HdrConflict: isHdr && StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_H264
                    readonly property bool badCodecForPacked444: isYuv444 && !isHdr &&
                                                                 (StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_H264 ||
                                                                  StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_AV1)
                    readonly property bool badRendererForPacked444: isYuv444 && !isHdr &&
                                                                    ((SystemProperties.isDarwin &&
                                                                      StreamingPreferences.rendererSelection !== StreamingPreferences.RS_AUTO &&
                                                                      StreamingPreferences.rendererSelection !== StreamingPreferences.RS_METAL) ||
                                                                     (SystemProperties.clientOs === "linux" &&
                                                                      StreamingPreferences.rendererSelection !== StreamingPreferences.RS_AUTO &&
                                                                      StreamingPreferences.rendererSelection !== StreamingPreferences.RS_VULKAN) ||
                                                                     (SystemProperties.clientOs === "windows" &&
                                                                      StreamingPreferences.rendererSelection !== StreamingPreferences.RS_AUTO))
                    readonly property int packedTileW: Math.floor((StreamingPreferences.width + 63) / 64) * 64
                    readonly property int packedHalfW: Math.floor((Math.floor((StreamingPreferences.width + 1) / 2) + 63) / 64) * 64
                    readonly property int packedTileH: Math.floor((StreamingPreferences.height + 63) / 64) * 64
                    readonly property bool packedResTooSmall: isYuv444 && !isHdr && (StreamingPreferences.width < 64 || StreamingPreferences.height < 64)
                    readonly property bool packedResExceeds4K: isYuv444 && !isHdr && ((packedTileW + packedHalfW) > 8192 || (2 * packedTileH) > 4352)
                    readonly property bool hasWarning: h264HdrConflict || badCodecForPacked444 || badRendererForPacked444 || packedResTooSmall || packedResExceeds4K

                    severity: hasWarning ? "warning" : (isLossless || isHdr || isYuv444 ? "info" : "muted")
                    text: {
                        if (isLossless) {
                            return qsTr("Streams pixel-for-pixel exact 8-bit RGB24 frames with per-frame hash verification (best over wired LAN). Bypasses HDR, YUV 4:4:4, lossy codec/decoder, and bitrate settings.")
                        }
                        if (h264HdrConflict) {
                            return qsTr("Conflict: H.264 does not support 10-bit HDR streaming. Switch Video codec to Automatic, HEVC, or AV1.")
                        }
                        if (hasWarning) {
                            var warnings = []
                            if (badCodecForPacked444) {
                                warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or HEVC codec; forcing H.264/AV1 falls back to 4:2:0 on hosts without native 4:4:4."))
                            }
                            if (badRendererForPacked444) {
                                if (SystemProperties.isDarwin) {
                                    warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or Metal renderer on macOS; Vulkan/AVSampleBufferDisplayLayer falls back to 4:2:0 on hosts without native 4:4:4."))
                                } else if (SystemProperties.clientOs === "linux") {
                                    warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or Vulkan renderer on Linux; other renderers fall back to 4:2:0 on hosts without native 4:4:4."))
                                } else {
                                    warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic renderer (D3D11VA) on Windows; other renderers fall back to 4:2:0 on hosts without native 4:4:4."))
                                }
                            }
                            if (packedResTooSmall) {
                                warnings.push(qsTr("Selected resolution is below the 64x64 minimum for packed hardware 4:4:4."))
                            } else if (packedResExceeds4K) {
                                warnings.push(qsTr("Selected resolution exceeds the default 4K (3840x2160) limit for packed hardware 4:4:4 on hosts without native 4:4:4."))
                            }
                            return warnings.join("\n")
                        }
                        if (isHdr && isYuv444) {
                            return qsTr("10-bit HDR + YUV 4:4:4 requires a host with native 10-bit 4:4:4 support. Packed hardware 4:4:4 cannot be combined with HDR and falls back to 10-bit HDR 4:2:0.")
                        }
                        if (isHdr) {
                            return qsTr("The stream will be 10-bit HDR-capable, though some games require an HDR monitor on the host PC.")
                        }
                        if (isYuv444) {
                            if (SystemProperties.isDarwin) {
                                return qsTr("Uses native 4:4:4 when the host supports it, or packed 10-bit HEVC YCoCg-R 4:4:4 via Metal on compatible hosts (4:2:0 fallback on legacy hosts).")
                            }
                            if (SystemProperties.clientOs === "windows") {
                                return qsTr("Uses native 4:4:4 when the host supports it, or packed 10-bit HEVC YCoCg-R 4:4:4 via D3D11VA on compatible hosts (4:2:0 fallback on unsupported hosts).")
                            }
                            if (SystemProperties.clientOs === "linux") {
                                return qsTr("Uses native 4:4:4 when the host supports it, or packed 10-bit HEVC YCoCg-R 4:4:4 via Vulkan on compatible hosts (4:2:0 fallback on unsupported hosts).")
                            }
                            return qsTr("Uses native 4:4:4 when the host supports it (falls back to 4:2:0 on unsupported hosts).")
                        }
                        return qsTr("Fastest 4:2:0 SDR streaming with lowest latency and bandwidth.")
                    }
                    actionText: {
                        if (h264HdrConflict || badCodecForPacked444) {
                            return qsTr("Switch codec to Automatic")
                        }
                        if (badRendererForPacked444) {
                            return qsTr("Switch renderer to Automatic")
                        }
                        return ""
                    }
                    secondaryActionText: (badCodecForPacked444 && badRendererForPacked444)
                                         ? qsTr("Switch renderer to Automatic")
                                         : ""
                    onActionTriggered: {
                        if (h264HdrConflict || badCodecForPacked444) {
                            StreamingPreferences.videoCodecConfig = StreamingPreferences.VCC_AUTO
                        } else if (badRendererForPacked444) {
                            StreamingPreferences.rendererSelection = StreamingPreferences.RS_AUTO
                        }
                    }
                    onSecondaryActionTriggered: {
                        StreamingPreferences.rendererSelection = StreamingPreferences.RS_AUTO
                    }
                }

                Rectangle {
                    id: losslessDisclosureHeader
                    width: parent.width
                    height: losslessDisclosureLabel.implicitHeight + 8
                    visible: !StreamingPreferences.enableLosslessMode
                    focus: true
                    activeFocusOnTab: true
                    radius: 4
                    color: activeFocus ? window.theme.bgHover : "transparent"
                    border.width: activeFocus ? 1 : 0
                    border.color: window.theme.accent

                    property bool expanded: false

                    Label {
                        id: losslessDisclosureLabel
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.leftMargin: 4
                        textFormat: Text.PlainText
                        text: (losslessDisclosureHeader.expanded ? "▾ " : "▸ ") + qsTr("Lossless defaults for per-PC overrides")
                        font.pointSize: 10
                        color: window.theme.accent
                    }

                    Keys.onSpacePressed: expanded = !expanded
                    Keys.onReturnPressed: expanded = !expanded
                    Keys.onEnterPressed: expanded = !expanded

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            losslessDisclosureHeader.forceActiveFocus(Qt.MouseFocusReason)
                            losslessDisclosureHeader.expanded = !losslessDisclosureHeader.expanded
                        }
                    }
                }

                Rectangle {
                    id: losslessPipelinePanel
                    width: parent.width
                    visible: StreamingPreferences.enableLosslessMode || losslessDisclosureHeader.expanded
                    implicitHeight: losslessPipelineColumn.implicitHeight + 14
                    radius: 6
                    color: window.theme.isDark ? "#1d2128" : "#f6f8fa"
                    border.width: 1
                    border.color: window.theme.border

                    Column {
                        id: losslessPipelineColumn
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: 8
                        spacing: 6

                        RowLayout {
                            width: parent.width
                            spacing: 10

                            Label {
                                Layout.fillWidth: true
                                text: qsTr("Client lossless decoder & renderer")
                                font.pointSize: 11
                                wrapMode: Text.Wrap
                            }

                            AutoResizingComboBox {
                                id: losslessDecoderCombo
                                model: ListModel {
                                    id: losslessDecoderListModel
                                    ListElement { text: qsTr("Automatic (GPU Compute / CPU)"); val: StreamingPreferences.LDM_AUTO }
                                    ListElement { text: qsTr("GPU Compute (Metal / D3D11 / Vulkan)"); val: StreamingPreferences.LDM_GPU }
                                    ListElement { text: qsTr("CPU SIMD (Software + SDL/Native)"); val: StreamingPreferences.LDM_CPU }
                                }
                                textRole: "text"
                                function reinitialize() {
                                    var saved = StreamingPreferences.losslessDecoderMode
                                    currentIndex = 0
                                    for (var i = 0; i < losslessDecoderListModel.count; i++) {
                                        if (losslessDecoderListModel.get(i).val === saved) {
                                            currentIndex = i
                                            break
                                        }
                                    }
                                    recalculateWidth()
                                }
                                Component.onCompleted: {
                                    reinitialize()
                                    languageChanged.connect(reinitialize)
                                }
                                onActivated: {
                                    StreamingPreferences.losslessDecoderMode = losslessDecoderListModel.get(currentIndex).val
                                }
                            }
                        }

                        Label {
                            width: parent.width
                            visible: settingsPage.perPcCount("losslessDecoder") > 0
                            textFormat: Text.PlainText
                            text: settingsPage.perPcBadgeText("losslessDecoder")
                            font.pointSize: 9
                            color: window.theme.infoText
                            wrapMode: Text.Wrap
                        }

                        RowLayout {
                            width: parent.width
                            spacing: 10

                            Label {
                                Layout.fillWidth: true
                                text: qsTr("Per-frame bit-exact hash verification")
                                font.pointSize: 11
                                wrapMode: Text.Wrap
                            }

                            AutoResizingComboBox {
                                id: losslessHashCombo
                                model: ListModel {
                                    id: losslessHashListModel
                                    ListElement { text: qsTr("CRC32C (Hardware Accelerated)"); val: StreamingPreferences.LHM_CRC32C }
                                    ListElement { text: qsTr("BLAKE3-256 (Cryptographic)"); val: StreamingPreferences.LHM_BLAKE3 }
                                    ListElement { text: qsTr("Off"); val: StreamingPreferences.LHM_OFF }
                                }
                                textRole: "text"
                                function reinitialize() {
                                    var saved = StreamingPreferences.losslessHashMode
                                    currentIndex = 0
                                    for (var i = 0; i < losslessHashListModel.count; i++) {
                                        if (losslessHashListModel.get(i).val === saved) {
                                            currentIndex = i
                                            break
                                        }
                                    }
                                    recalculateWidth()
                                }
                                Component.onCompleted: {
                                    reinitialize()
                                    languageChanged.connect(reinitialize)
                                }
                                onActivated: {
                                    StreamingPreferences.losslessHashMode = losslessHashListModel.get(currentIndex).val
                                }
                            }
                        }

                        RowLayout {
                            width: parent.width
                            spacing: 10

                            Label {
                                Layout.fillWidth: true
                                text: qsTr("Host lossless encoder")
                                font.pointSize: 11
                                wrapMode: Text.Wrap
                            }

                            AutoResizingComboBox {
                                id: losslessHostEncCombo
                                model: ListModel {
                                    id: losslessHostEncListModel
                                    ListElement { text: qsTr("Automatic (GPU Compute / CPU)"); val: StreamingPreferences.LHEM_AUTO }
                                    ListElement { text: qsTr("GPU Compute"); val: StreamingPreferences.LHEM_GPU }
                                    ListElement { text: qsTr("CPU SIMD"); val: StreamingPreferences.LHEM_CPU }
                                }
                                textRole: "text"
                                function reinitialize() {
                                    var saved = StreamingPreferences.losslessHostEncoderMode
                                    currentIndex = 0
                                    for (var i = 0; i < losslessHostEncListModel.count; i++) {
                                        if (losslessHostEncListModel.get(i).val === saved) {
                                            currentIndex = i
                                            break
                                        }
                                    }
                                    recalculateWidth()
                                }
                                Component.onCompleted: {
                                    reinitialize()
                                    languageChanged.connect(reinitialize)
                                }
                                onActivated: {
                                    StreamingPreferences.losslessHostEncoderMode = losslessHostEncListModel.get(currentIndex).val
                                }
                            }
                        }
                    }
                }

                Rectangle {
                    id: lossyDisclosureHeader
                    width: parent.width
                    height: lossyDisclosureLabel.implicitHeight + 8
                    visible: StreamingPreferences.enableLosslessMode
                    focus: true
                    activeFocusOnTab: true
                    radius: 4
                    color: activeFocus ? window.theme.bgHover : "transparent"
                    border.width: activeFocus ? 1 : 0
                    border.color: window.theme.accent

                    Label {
                        id: lossyDisclosureLabel
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.leftMargin: 4
                        textFormat: Text.PlainText
                        text: (settingsPage.showLossyDefaultsInLossless ? "▾ " : "▸ ") +
                              (settingsPage.hasPerPcLossyOverrides
                               ? qsTr("Lossy defaults for per-PC overrides (Active on paired PCs)")
                               : qsTr("Lossy defaults for per-PC overrides"))
                        font.pointSize: 10
                        color: window.theme.accent
                    }

                    Keys.onSpacePressed: settingsPage.toggleLossyDefaultsDisclosure()
                    Keys.onReturnPressed: settingsPage.toggleLossyDefaultsDisclosure()
                    Keys.onEnterPressed: settingsPage.toggleLossyDefaultsDisclosure()

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            lossyDisclosureHeader.forceActiveFocus(Qt.MouseFocusReason)
                            settingsPage.toggleLossyDefaultsDisclosure()
                        }
                    }
                }

                Column {
                    width: parent.width
                    spacing: 4
                    visible: !StreamingPreferences.enableLosslessMode || settingsPage.showLossyDefaultsInLossless
                    enabled: !StreamingPreferences.enableLosslessMode || settingsPage.showLossyDefaultsInLossless
                    opacity: enabled ? 1.0 : 0.45

                    Label {
                        width: parent.width
                        id: bitrateTitle
                        text: qsTr("Video bitrate:")
                        font.pointSize: 12
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        id: bitrateDesc
                        text: qsTr("Lower the bitrate on slower connections. Raise the bitrate to increase image quality.")
                        font.pointSize: 9
                        wrapMode: Text.Wrap
                    }

                    Row {
                        width: parent.width
                        spacing: 5

                        Slider {
                            id: slider

                            value: StreamingPreferences.bitrateKbps

                            stepSize: 500
                            from : 500
                            to: StreamingPreferences.unlockBitrate ? 500000 : 150000

                            snapMode: "SnapOnRelease"
                            width: Math.min(bitrateDesc.implicitWidth, parent.width - (resetBitrateButton.visible ? resetBitrateButton.width + parent.spacing : 0))

                            onValueChanged: {
                                bitrateTitle.text = qsTr("Video bitrate: %1 Mbps").arg(value / 1000.0)
                                StreamingPreferences.bitrateKbps = value
                            }

                            onMoved: {
                                StreamingPreferences.autoAdjustBitrate = false
                            }

                            Component.onCompleted: {
                                // Refresh the text after translations change
                                languageChanged.connect(valueChanged)
                            }
                        }

                        Button {
                            id: resetBitrateButton
                            text: qsTr("Use Default (%1 Mbps)").arg(StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444) / 1000.0)
                            visible: StreamingPreferences.bitrateKbps !== StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444)
                            onClicked: {
                                var defaultBitrate = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444)
                                StreamingPreferences.bitrateKbps = defaultBitrate
                                StreamingPreferences.autoAdjustBitrate = true
                                slider.value = defaultBitrate
                            }
                        }
                    }
                }

                Label {
                    width: parent.width
                    visible: StreamingPreferences.enableLosslessMode && !settingsPage.showLossyDefaultsInLossless
                    text: qsTr("Video bitrate is bypassed in Bit-Exact Lossless mode (expand above to edit lossy defaults for per-PC overrides).")
                    font.pointSize: 9
                    color: window.theme.textSecondary
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    id: windowModeTitle
                    text: qsTr("Display mode")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.hasDesktopEnvironment
                }

                AutoResizingComboBox {
                    function createModel() {
                        var model = Qt.createQmlObject('import QtQuick 2.0; ListModel {}', parent, '')

                        model.append({
                                         text: qsTr("Fullscreen"),
                                         val: StreamingPreferences.WM_FULLSCREEN
                                     })

                        model.append({
                                         text: qsTr("Borderless windowed"),
                                         val: StreamingPreferences.WM_FULLSCREEN_DESKTOP
                                     })

                        model.append({
                                         text: qsTr("Windowed"),
                                         val: StreamingPreferences.WM_WINDOWED
                                     })


                        // Set the recommended option based on the OS
                        for (var i = 0; i < model.count; i++) {
                            var thisWm = model.get(i).val;
                            if (thisWm === StreamingPreferences.recommendedFullScreenMode) {
                                model.get(i).text += " " + qsTr("(Recommended)")
                                model.move(i, 0, 1)
                                break
                            }
                        }

                        return model
                    }

                    function syncIndex() {
                        if (!visible) {
                            return
                        }
                        var savedWm = StreamingPreferences.windowMode
                        for (var i = 0; i < model.count; i++) {
                            if (savedWm === model.get(i).val) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    // This is used on initialization and upon retranslation
                    function reinitialize() {
                        if (!visible) {
                            // Do nothing if the control won't even be visible
                            return
                        }

                        model = createModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    Connections {
                        target: StreamingPreferences
                        function onWindowModeChanged() { windowModeComboBox.syncIndex() }
                    }

                    id: windowModeComboBox
                    visible: SystemProperties.hasDesktopEnvironment
                    enabled: !SystemProperties.rendererAlwaysFullScreen
                    hoverEnabled: true
                    textRole: "text"
                    onActivated: {
                        StreamingPreferences.windowMode = model.get(currentIndex).val
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Fullscreen generally provides the best performance, but borderless windowed may work better with features like macOS Spaces, Alt+Tab, screenshot tools, on-screen overlays, etc.")
                }

                Label {
                    width: parent.width
                    visible: SystemProperties.hasDesktopEnvironment &&
                             StreamingPreferences.windowMode === StreamingPreferences.WM_FULLSCREEN &&
                             StreamingPreferences.separateStreamWindow
                    textFormat: Text.PlainText
                    text: qsTr("Fullscreen mode overrides Session windows to Single-window while streaming.")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    text: qsTr("Frame synchronization")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    id: vsyncModeComboBox
                    textRole: "text"
                    enabledRole: "itemEnabled"
                    hoverEnabled: true

                    function buildModel() {
                        return [
                            { text: qsTr("Off (Lowest latency)"), val: StreamingPreferences.VSM_OFF, itemEnabled: true },
                            { text: qsTr("V-Sync"), val: StreamingPreferences.VSM_VSYNC, itemEnabled: true },
                            {
                                text: qsTr("V-Sync + Frame pacing (Smoothest)"),
                                val: StreamingPreferences.VSM_VSYNC_FRAME_PACING,
                                itemEnabled: !StreamingPreferences.enableLosslessMode
                            }
                        ]
                    }

                    function syncIndex() {
                        var current = StreamingPreferences.vsyncMode()
                        if (StreamingPreferences.enableLosslessMode && current === StreamingPreferences.VSM_VSYNC_FRAME_PACING) {
                            current = StreamingPreferences.VSM_VSYNC
                        }
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    Connections {
                        target: StreamingPreferences
                        function onEnableLosslessModeChanged() { vsyncModeComboBox.reinitialize() }
                        function onEnableVsyncChanged() { vsyncModeComboBox.syncIndex() }
                        function onFramePacingChanged() { vsyncModeComboBox.syncIndex() }
                    }

                    onActivated: function(idx) {
                        var targetIdx = (idx !== undefined) ? idx : currentIndex
                        if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                            return
                        }
                        StreamingPreferences.setVsyncMode(model[currentIndex].val)
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Disabling V-Sync allows sub-frame rendering latency, but may show tearing. Frame pacing reduces micro-stutter when V-Sync is enabled.")
                }

                Label {
                    width: parent.width
                    visible: StreamingPreferences.enableLosslessMode && StreamingPreferences.enableVsync && StreamingPreferences.framePacing
                    textFormat: Text.PlainText
                    text: qsTr("Overridden to V-Sync while Bit-Exact Lossless is active (frame pacing applies to compressed video only).")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }
            }
        }

        SettingsGroupBox {

            id: audioSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Audio Settings")
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: resAudioTitle
                    text: qsTr("Audio configuration")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        var saved_audio = StreamingPreferences.audioConfig
                        currentIndex = 0
                        for (var i = 0; i < audioListModel.count; i++) {
                            var el_audio = audioListModel.get(i).val;
                            if (saved_audio === el_audio) {
                                currentIndex = i
                                break
                            }
                        }
                        activated(currentIndex)
                    }

                    id: audioComboBox
                    textRole: "text"
                    model: ListModel {
                        id: audioListModel
                        ListElement {
                            text: qsTr("Stereo")
                            val: StreamingPreferences.AC_STEREO
                        }
                        ListElement {
                            text: qsTr("5.1 surround sound")
                            val: StreamingPreferences.AC_51_SURROUND
                        }
                        ListElement {
                            text: qsTr("7.1 surround sound")
                            val: StreamingPreferences.AC_71_SURROUND
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.audioConfig = audioListModel.get(currentIndex).val
                    }
                }


                CheckBox {
                    id: audioPcCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Mute host PC speakers while streaming")
                    font.pointSize: 12
                    checked: !StreamingPreferences.playAudioOnHost
                    onCheckedChanged: {
                        StreamingPreferences.playAudioOnHost = !checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("You must restart any game currently in progress for this setting to take effect")
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("muteHostSpeakers") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("muteHostSpeakers")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                CheckBox {
                    id: muteOnFocusLossCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Mute audio stream when Moonlight is not the active window")
                    font.pointSize: 12
                    visible: SystemProperties.hasDesktopEnvironment
                    checked: StreamingPreferences.muteOnFocusLoss
                    onCheckedChanged: {
                        StreamingPreferences.muteOnFocusLoss = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Mutes Moonlight's audio when you Alt+Tab out of the stream or click on a different window.")
                }

                // secure-desktop-stream: microphone passthrough
                Label {
                    width: parent.width
                    text: qsTr("Microphone passthrough")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: StreamingPreferences.micCaptureSupported
                }

                AutoResizingComboBox {
                    id: micModeComboBox
                    visible: StreamingPreferences.micCaptureSupported
                    textRole: "text"
                    hoverEnabled: true

                    function buildModel() {
                        return [
                            { text: qsTr("Off"), val: StreamingPreferences.MM_OFF },
                            { text: qsTr("On (With echo cancellation)"), val: StreamingPreferences.MM_ON_ECHO_CANCEL },
                            { text: qsTr("On (Raw, no echo cancellation)"), val: StreamingPreferences.MM_ON_RAW }
                        ]
                    }

                    function syncIndex() {
                        if (!visible) {
                            return
                        }
                        var current = StreamingPreferences.micMode()
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        if (!visible) {
                            return
                        }
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    onActivated: {
                        var prevPassthrough = StreamingPreferences.micPassthrough
                        StreamingPreferences.setMicMode(model[currentIndex].val)
                        if (!prevPassthrough && StreamingPreferences.micPassthrough) {
                            // Ask for macOS microphone access now rather than mid-stream
                            StreamingPreferences.requestMicrophonePermission()
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Only works with hosts that offer microphone passthrough to this client. Press Ctrl+Alt+Shift+U during the stream to mute or unmute.")
                }
            }
        }

        SettingsGroupBox {
            id: hostSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Host Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: optimizeGameSettingsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Optimize game settings for streaming")
                    font.pointSize:  12
                    checked: StreamingPreferences.gameOptimizations
                    onCheckedChanged: {
                        StreamingPreferences.gameOptimizations = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 6000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Requests optimized in-game settings for streaming. On Sunshine hosts, display resolution switching is controlled independently by Host resolution matching.")
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("gameOptimizations") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("gameOptimizations")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                CheckBox {
                    id: quitAppAfter
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Quit app on host PC after ending stream")
                    font.pointSize: 12
                    checked: StreamingPreferences.quitAppAfter
                    onCheckedChanged: {
                        StreamingPreferences.quitAppAfter = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This will close the app or game you are streaming when you end your stream. You will lose any unsaved progress!")
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("quitAppAfter") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("quitAppAfter")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }
            }
        }

        SettingsGroupBox {
            id: uiSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("UI Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: languageTitle
                    text: qsTr("Language")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        var saved_language = StreamingPreferences.language
                        currentIndex = 0
                        for (var i = 0; i < languageListModel.count; i++) {
                            var el_language = languageListModel.get(i).val;
                            if (saved_language === el_language) {
                                currentIndex = i
                                break
                            }
                        }

                        activated(currentIndex)
                    }

                    id: languageComboBox
                    textRole: "text"
                    model: ListModel {
                        id: languageListModel
                        ListElement {
                            text: qsTr("Automatic")
                            val: StreamingPreferences.LANG_AUTO
                        }
                        ListElement {
                            text: "Deutsch" // German
                            val: StreamingPreferences.LANG_DE
                        }
                        ListElement {
                            text: "English"
                            val: StreamingPreferences.LANG_EN
                        }
                        ListElement {
                            text: "Français" // French
                            val: StreamingPreferences.LANG_FR
                        }
                        ListElement {
                            text: "简体中文" // Simplified Chinese
                            val: StreamingPreferences.LANG_ZH_CN
                        }
                        ListElement {
                            text: "Norwegian Bokmål"
                            val: StreamingPreferences.LANG_NB_NO
                        }
                        ListElement {
                            text: "русский" // Russian
                            val: StreamingPreferences.LANG_RU
                        }
                        ListElement {
                            text: "Español" // Spanish
                            val: StreamingPreferences.LANG_ES
                        }
                        ListElement {
                            text: "日本語" // Japanese
                            val: StreamingPreferences.LANG_JA
                        }
                        ListElement {
                            text: "Tiếng Việt" // Vietnamese
                            val: StreamingPreferences.LANG_VI
                        }
                        ListElement {
                            text: "ภาษาไทย" // Thai
                            val: StreamingPreferences.LANG_TH
                        }
                        ListElement {
                            text: "한국어" // Korean
                            val: StreamingPreferences.LANG_KO
                        }
                        ListElement {
                            text: "Magyar" // Hungarian
                            val: StreamingPreferences.LANG_HU
                        }
                        ListElement {
                            text: "Nederlands" // Dutch
                            val: StreamingPreferences.LANG_NL
                        }
                        ListElement {
                            text: "Svenska" // Swedish
                            val: StreamingPreferences.LANG_SV
                        }
                        ListElement {
                            text: "Türkçe" // Turkish
                            val: StreamingPreferences.LANG_TR
                        }
                        /* ListElement {
                            text: "Українська" // Ukrainian
                            val: StreamingPreferences.LANG_UK
                        } */
                        ListElement {
                            text: "繁體中文" // Traditional Chinese
                            val: StreamingPreferences.LANG_ZH_TW
                        }
                        ListElement {
                            text: "Português" // Portuguese
                            val: StreamingPreferences.LANG_PT
                        }
                        ListElement {
                            text: "Português do Brasil" // Brazilian Portuguese
                            val: StreamingPreferences.LANG_PT_BR
                        }
                        ListElement {
                            text: "Ελληνικά" // Greek
                            val: StreamingPreferences.LANG_EL
                        }
                        ListElement {
                            text: "Italiano" // Italian
                            val: StreamingPreferences.LANG_IT
                        }
                        /* ListElement {
                            text: "हिन्दी, हिंदी" // Hindi
                            val: StreamingPreferences.LANG_HI
                        } */
                        ListElement {
                            text: "Język polski" // Polish
                            val: StreamingPreferences.LANG_PL
                        }
                        ListElement {
                            text: "Čeština" // Czech
                            val: StreamingPreferences.LANG_CS
                        }
                        /* ListElement {
                            text: "עִבְרִית" // Hebrew
                            val: StreamingPreferences.LANG_HE
                        } */
                        /* ListElement {
                            text: "کرمانجیی خواروو" // Central Kurdish
                            val: StreamingPreferences.LANG_CKB
                        } */
                        /* ListElement {
                            text: "Lietuvių kalba" // Lithuanian
                            val: StreamingPreferences.LANG_LT
                        } */
                        /* ListElement {
                            text: "Eesti" // Estonian
                            val: StreamingPreferences.LANG_ET
                        } */
                        ListElement {
                            text: "Български" // Bulgarian
                            val: StreamingPreferences.LANG_BG
                        }
                        /* ListElement {
                            text: "Esperanto"
                            val: StreamingPreferences.LANG_EO
                        } */
                        ListElement {
                            text: "தமிழ்" // Tamil
                            val: StreamingPreferences.LANG_TA
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        // Retranslating is expensive, so only do it if the language actually changed
                        var new_language = languageListModel.get(currentIndex).val
                        if (StreamingPreferences.language !== new_language) {
                            StreamingPreferences.language = languageListModel.get(currentIndex).val
                            if (!StreamingPreferences.retranslate()) {
                                ToolTip.show(qsTr("You must restart Moonlight for this change to take effect"), 5000)
                            }
                            else {
                                // Force the back operation to pop any AppView pages that exist.
                                // The AppView stops working after retranslate() for some reason.
                                window.clearOnBack = true

                                // Signal other controls to adjust their text
                                languageChanged()
                            }
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: uiDisplayModeTitle
                    text: qsTr("GUI display mode")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.hasDesktopEnvironment
                }

                AutoResizingComboBox {
                    function syncIndex() {
                        if (!visible) {
                            return
                        }
                        var saved_uidisplaymode = StreamingPreferences.uiDisplayMode
                        for (var i = 0; i < uiDisplayModeListModel.count; i++) {
                            if (saved_uidisplaymode === uiDisplayModeListModel.get(i).val) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        syncIndex()
                    }

                    Connections {
                        target: StreamingPreferences
                        function onUiDisplayModeChanged() { uiDisplayModeComboBox.syncIndex() }
                    }

                    id: uiDisplayModeComboBox
                    visible: SystemProperties.hasDesktopEnvironment
                    textRole: "text"
                    model: ListModel {
                        id: uiDisplayModeListModel
                        ListElement {
                            text: qsTr("Windowed")
                            val: StreamingPreferences.UI_WINDOWED
                        }
                        ListElement {
                            text: qsTr("Maximized")
                            val: StreamingPreferences.UI_MAXIMIZED
                        }   
                        ListElement {
                            text: qsTr("Fullscreen")
                            val: StreamingPreferences.UI_FULLSCREEN
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.uiDisplayMode = uiDisplayModeListModel.get(currentIndex).val
                    }
                }

                Label {
                    width: parent.width
                    text: qsTr("Session windows")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.hasDesktopEnvironment
                }

                AutoResizingComboBox {
                    id: sessionWindowsComboBox
                    visible: SystemProperties.hasDesktopEnvironment
                    enabled: !settingsPage.fullscreenOverridesSessionWindows
                    opacity: enabled ? 1.0 : 0.45
                    textRole: "text"
                    hoverEnabled: true
                    displayText: settingsPage.fullscreenOverridesSessionWindows
                                 ? qsTr("Single-window (Overridden by Fullscreen mode)")
                                 : currentText

                    function buildModel() {
                        return [
                            { text: qsTr("Multi-window (keep main window open — multiple PCs)"), val: true },
                            { text: qsTr("Single-window (hide main window while streaming)"), val: false }
                        ]
                    }

                    function syncIndex() {
                        if (!visible) {
                            return
                        }
                        var current = settingsPage.fullscreenOverridesSessionWindows
                                      ? false
                                      : StreamingPreferences.separateStreamWindow
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        if (!visible) {
                            return
                        }
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    Connections {
                        target: StreamingPreferences
                        function onWindowModeChanged() { sessionWindowsComboBox.syncIndex() }
                        function onUiDisplayModeChanged() { sessionWindowsComboBox.syncIndex() }
                        function onSeparateStreamWindowChanged() { sessionWindowsComboBox.syncIndex() }
                    }

                    onActivated: {
                        StreamingPreferences.separateStreamWindow = !!model[currentIndex].val
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 6000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Multi-window keeps the main Moonlight window open and launches each PC stream in its own window so you can connect to multiple computers at the same time.")
                }

                InlineNoticeBanner {
                    id: sessionWindowsBanner
                    width: parent.width
                    visible: SystemProperties.hasDesktopEnvironment &&
                             (StreamingPreferences.separateStreamWindow || settingsPage.fullscreenOverridesSessionWindows)

                    readonly property bool exclusiveStreamConflict: StreamingPreferences.windowMode === StreamingPreferences.WM_FULLSCREEN
                    readonly property bool fullscreenGuiConflict: StreamingPreferences.uiDisplayMode === StreamingPreferences.UI_FULLSCREEN
                    readonly property bool hasOverride: settingsPage.fullscreenOverridesSessionWindows

                    severity: "info"
                    text: {
                        if (SystemProperties.rendererAlwaysFullScreen) {
                            return qsTr("Fullscreen mode overrides Session windows to Single-window because the active video renderer requires fullscreen output.")
                        }
                        if (exclusiveStreamConflict && fullscreenGuiConflict) {
                            return qsTr("Fullscreen mode overrides Session windows to Single-window while Display mode and GUI display mode are set to Fullscreen.")
                        }
                        if (exclusiveStreamConflict) {
                            return qsTr("Fullscreen mode overrides Session windows to Single-window while Display mode is set to Fullscreen.")
                        }
                        if (fullscreenGuiConflict) {
                            return qsTr("Fullscreen mode overrides Session windows to Single-window while GUI display mode is set to Fullscreen.")
                        }
                        if (StreamingPreferences.backgroundGamepad) {
                            return qsTr("Active: Each stream opens in its own window. Note: Background gamepad input is enabled, so gamepad presses will go to all open stream windows.")
                        }
                        return qsTr("Active: Main window stays open and each PC stream opens in a separate window.")
                    }
                    actionText: {
                        if (SystemProperties.rendererAlwaysFullScreen) {
                            return ""
                        }
                        if (exclusiveStreamConflict) {
                            return qsTr("Switch to Borderless windowed")
                        }
                        if (fullscreenGuiConflict) {
                            return qsTr("Switch GUI to Windowed")
                        }
                        if (StreamingPreferences.backgroundGamepad) {
                            return qsTr("Disable background gamepad")
                        }
                        return ""
                    }
                    secondaryActionText: (!SystemProperties.rendererAlwaysFullScreen && exclusiveStreamConflict && fullscreenGuiConflict)
                                         ? qsTr("Switch GUI to Windowed")
                                         : ""
                    onActionTriggered: {
                        if (exclusiveStreamConflict) {
                            StreamingPreferences.windowMode = StreamingPreferences.WM_FULLSCREEN_DESKTOP
                        } else if (fullscreenGuiConflict) {
                            StreamingPreferences.uiDisplayMode = StreamingPreferences.UI_WINDOWED
                        } else if (StreamingPreferences.backgroundGamepad) {
                            StreamingPreferences.backgroundGamepad = false
                        }
                    }
                    onSecondaryActionTriggered: {
                        StreamingPreferences.uiDisplayMode = StreamingPreferences.UI_WINDOWED
                    }
                }

                CheckBox {
                    id: connectionWarningsCheck
                    width: parent.width
                    text: qsTr("Show connection quality warnings")
                    font.pointSize: 12
                    checked: StreamingPreferences.connectionWarnings
                    onCheckedChanged: {
                        StreamingPreferences.connectionWarnings = checked
                    }
                }

                CheckBox {
                    id: configurationWarningsCheck
                    width: parent.width
                    text: qsTr("Show configuration warnings")
                    font.pointSize: 12
                    checked: StreamingPreferences.configurationWarnings
                    onCheckedChanged: {
                        StreamingPreferences.configurationWarnings = checked
                    }
                }

                CheckBox {
                    id: keepAwakeCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Keep the display awake while streaming")
                    font.pointSize: 12
                    checked: StreamingPreferences.keepAwake
                    onCheckedChanged: {
                        StreamingPreferences.keepAwake = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Prevents the screensaver from starting or the display from going to sleep while streaming.")
                }
            }
        }
    }

    Column {
        padding: 10
        rightPadding: 20
        anchors.left: settingsColumn1.right
        id: settingsColumn2
        width: settingsPage.width / 2
        spacing: 15

        SettingsGroupBox {
            id: inputSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Input Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: absoluteMouseCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Optimize mouse for remote desktop instead of games")
                    font.pointSize:  12
                    checked: StreamingPreferences.absoluteMouseMode
                    onCheckedChanged: {
                        StreamingPreferences.absoluteMouseMode = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 10000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This enables seamless mouse control without capturing the client's mouse cursor, and renders the host's hardware cursor locally (SDCU) in Bit-Exact Lossless mode. It is ideal for remote desktop usage but will not work in most games.") + " " +
                                  qsTr("You can toggle this while streaming using Ctrl+Alt+Shift+M.") + "\n\n" +
                                  qsTr("NOTE: Due to a bug in GeForce Experience, this option may not work properly if your host PC has multiple monitors.")
                }

                Row {
                    spacing: 5
                    width: parent.width

                    CheckBox {
                        id: captureSysKeysCheck
                        hoverEnabled: true
                        text: qsTr("Capture system keyboard shortcuts")
                        font.pointSize: 12
                        enabled: SystemProperties.hasDesktopEnvironment
                        checked: StreamingPreferences.captureSysKeysMode !== StreamingPreferences.CSK_OFF || !SystemProperties.hasDesktopEnvironment

                        ToolTip.delay: 1000
                        ToolTip.timeout: 10000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("This enables the capture of system-wide keyboard shortcuts like Alt+Tab that would normally be handled by the client OS while streaming.") + "\n\n" +
                                      qsTr("NOTE: Certain keyboard shortcuts like Ctrl+Alt+Del on Windows cannot be intercepted by any application, including Moonlight.") + "\n\n" +
                                      qsTr("While system shortcuts are captured, use Ctrl+Alt+Shift+Q to disconnect the stream or Ctrl+Alt+Shift+Z to release capture.")
                    }

                    AutoResizingComboBox {
                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            if (!visible) {
                                // Do nothing if the control won't even be visible
                                return
                            }

                            var saved_syskeysmode = StreamingPreferences.captureSysKeysMode
                            currentIndex = 0
                            for (var i = 0; i < captureSysKeysModeListModel.count; i++) {
                                var el_syskeysmode = captureSysKeysModeListModel.get(i).val;
                                if (saved_syskeysmode === el_syskeysmode) {
                                    currentIndex = i
                                    break
                                }
                            }

                            activated(currentIndex)
                        }

                        enabled: captureSysKeysCheck.checked && captureSysKeysCheck.enabled
                        textRole: "text"
                        model: ListModel {
                            id: captureSysKeysModeListModel
                            ListElement {
                                text: qsTr("in fullscreen")
                                val: StreamingPreferences.CSK_FULLSCREEN
                            }
                            ListElement {
                                text: qsTr("always")
                                val: StreamingPreferences.CSK_ALWAYS
                            }
                        }

                        function updatePref() {
                            if (!enabled) {
                                StreamingPreferences.captureSysKeysMode = StreamingPreferences.CSK_OFF
                            }
                            else {
                                StreamingPreferences.captureSysKeysMode = captureSysKeysModeListModel.get(currentIndex).val
                            }
                        }

                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated: {
                            updatePref()
                        }

                        // This handles transition of the checkbox state
                        onEnabledChanged: {
                            updatePref()
                        }
                    }
                }

                CheckBox {
                    id: absoluteTouchCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Use touchscreen as a virtual trackpad")
                    font.pointSize:  12
                    checked: !StreamingPreferences.absoluteTouchMode
                    onCheckedChanged: {
                        StreamingPreferences.absoluteTouchMode = !checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("When checked, the touchscreen acts like a trackpad. When unchecked, the touchscreen will directly control the mouse pointer.")
                }

                CheckBox {
                    id: swapMouseButtonsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Swap left and right mouse buttons")
                    font.pointSize:  12
                    checked: StreamingPreferences.swapMouseButtons
                    onCheckedChanged: {
                        StreamingPreferences.swapMouseButtons = checked
                    }
                }

                Row {
                    id: shortcutTranslationRow
                    spacing: 8
                    width: parent.width

                    Label {
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.PlainText
                        text: qsTr("Keyboard shortcut translation:")
                        font.pointSize: 12

                        MouseArea {
                            id: shortcutTranslationHover
                            anchors.fill: parent
                            hoverEnabled: true
                            acceptedButtons: Qt.NoButton
                        }

                        ToolTip.delay: 1000
                        ToolTip.timeout: 7000
                        ToolTip.visible: shortcutTranslationHover.containsMouse
                        ToolTip.text: qsTr("Translates familiar OS shortcuts (copy/paste, undo, word/line navigation, terminal shortcuts, and Cmd/Ctrl equivalents) between your client OS and the remote host OS. Press Ctrl+Alt+Shift+T in stream to toggle.")
                    }

                    AutoResizingComboBox {
                        id: shortcutTranslationCombo
                        textRole: "text"
                        model: (SystemProperties.isDarwin ||
                                StreamingPreferences.shortcutTranslationMode === StreamingPreferences.STM_SWAP_CMD_CTRL)
                               ? [
                                     { text: qsTr("Match remote OS (Idiomatic)"), val: StreamingPreferences.STM_AUTO },
                                     { text: qsTr("Off (Raw passthrough)"), val: StreamingPreferences.STM_OFF },
                                     { text: qsTr("Swap Command & Control (Legacy)"), val: StreamingPreferences.STM_SWAP_CMD_CTRL }
                                 ]
                               : [
                                     { text: qsTr("Match remote OS (Idiomatic)"), val: StreamingPreferences.STM_AUTO },
                                     { text: qsTr("Off (Raw passthrough)"), val: StreamingPreferences.STM_OFF }
                                 ]

                        function syncIndex() {
                            var saved = StreamingPreferences.shortcutTranslationMode
                            for (var i = 0; i < model.length; i++) {
                                if (model[i].val === saved) {
                                    currentIndex = i
                                    return
                                }
                            }
                            currentIndex = 0
                        }

                        Component.onCompleted: {
                            syncIndex()
                            recalculateWidth()
                        }

                        Connections {
                            target: StreamingPreferences
                            onShortcutTranslationModeChanged: shortcutTranslationCombo.syncIndex()
                        }

                        onActivated: {
                            var nextVal = model[currentIndex].val
                            StreamingPreferences.shortcutTranslationMode = nextVal
                            StreamingPreferences.swapCmdCtrl = (nextVal === StreamingPreferences.STM_SWAP_CMD_CTRL)
                            StreamingPreferences.save()
                            ShortcutConflictsController.refresh()
                        }
                    }
                }

                Label {
                    width: parent.width
                    visible: settingsPage.perPcCount("shortcutTranslation") > 0
                    textFormat: Text.PlainText
                    text: settingsPage.perPcBadgeText("shortcutTranslation")
                    font.pointSize: 9
                    color: window.theme.infoText
                    wrapMode: Text.Wrap
                }

                InlineNoticeBanner {
                    id: shortcutConflictsBanner
                    width: parent.width
                    visible: ShortcutConflictsController.activeFixableCount > 0
                    severity: "warning"
                    text: qsTr("%1 local OS shortcut conflict(s) may intercept remote shortcuts while streaming.")
                          .arg(ShortcutConflictsController.activeFixableCount)
                    actionText: qsTr("Fix shortcuts...")
                    onActionTriggered: shortcutConflictsSettingsDialog.open()
                }

                Button {
                    text: qsTr("Blocked & OS shortcuts...")
                    font.pointSize: 11
                    onClicked: shortcutConflictsSettingsDialog.open()
                }

                ShortcutConflictsDialog {
                    id: shortcutConflictsSettingsDialog
                    launchMode: false
                    targetHostOs: ""
                    targetHostFingerprint: ""
                }

                CheckBox {
                    id: reverseScrollButtonsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Reverse mouse scrolling direction")
                    font.pointSize: 12
                    checked: StreamingPreferences.reverseScrollDirection
                    onCheckedChanged: {
                        StreamingPreferences.reverseScrollDirection = checked
                    }
                }
            }
        }

        SettingsGroupBox {
            id: gamepadSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Gamepad Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: swapFaceButtonsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Swap A/B and X/Y gamepad buttons")
                    font.pointSize: 12
                    checked: StreamingPreferences.swapFaceButtons
                    onCheckedChanged: {
                        StreamingPreferences.swapFaceButtons = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This switches gamepads into a Nintendo-style button layout")
                }

                CheckBox {
                    id: singleControllerCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Force gamepad #1 always connected")
                    font.pointSize:  12
                    checked: !StreamingPreferences.multiController
                    onCheckedChanged: {
                        StreamingPreferences.multiController = !checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Forces a single gamepad to always stay connected to the host, even if no gamepads are actually connected to this PC.") + " " +
                                  qsTr("Only enable this option when streaming a game that doesn't support gamepads being connected after startup.")
                }

                CheckBox {
                    id: gamepadMouseCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Enable mouse control with gamepads by holding the 'Start' button")
                    font.pointSize: 12
                    checked: StreamingPreferences.gamepadMouse
                    onCheckedChanged: {
                        StreamingPreferences.gamepadMouse = checked
                    }
                }

                CheckBox {
                    id: backgroundGamepadCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Process gamepad input when Moonlight is in the background")
                    font.pointSize: 12
                    visible: SystemProperties.hasDesktopEnvironment
                    checked: StreamingPreferences.backgroundGamepad
                    onCheckedChanged: {
                        StreamingPreferences.backgroundGamepad = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Allows Moonlight to capture gamepad inputs even if it's not the current window in focus")
                }
            }
        }

        // secure-desktop-stream: clipboard and file transfer
        SettingsGroupBox {
            id: sdsSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Clipboard and File Transfer")

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: sdsClipboardSyncCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Share the clipboard with the host while streaming")
                    font.pointSize: 12
                    checked: StreamingPreferences.clipboardSync
                    onCheckedChanged: {
                        StreamingPreferences.clipboardSync = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Text and images copied on either side become available on the other side. The host must grant this client clipboard permission.")
                }

                Label {
                    width: parent.width
                    text: qsTr("File transfer")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    id: fileTransferModeComboBox
                    textRole: "text"
                    hoverEnabled: true

                    function buildModel() {
                        return [
                            { text: qsTr("Off"), val: StreamingPreferences.FTM_OFF },
                            { text: qsTr("On (Manual download)"), val: StreamingPreferences.FTM_MANUAL },
                            { text: qsTr("On (Auto-download host outbox)"), val: StreamingPreferences.FTM_AUTO_DOWNLOAD }
                        ]
                    }

                    function syncIndex() {
                        var current = StreamingPreferences.fileTransferMode()
                        for (var i = 0; i < model.length; i++) {
                            if (model[i].val === current) {
                                currentIndex = i
                                recalculateWidth()
                                return
                            }
                        }
                        currentIndex = 0
                        recalculateWidth()
                    }

                    function reinitialize() {
                        model = buildModel()
                        syncIndex()
                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    onActivated: {
                        StreamingPreferences.setFileTransferMode(model[currentIndex].val)
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Drop files onto the stream window or press Ctrl+Alt+Shift+F to select files for the host inbox. Files in the host outbox are saved to Downloads/Moonlight (Ctrl+Alt+Shift+O downloads them on demand).")
                }

                CheckBox {
                    id: sdsFileClipboardCheck
                    visible: SystemProperties.isDarwin
                    hoverEnabled: true
                    width: parent.width
                    enabled: sdsClipboardSyncCheck.checked && StreamingPreferences.fileTransfer
                    text: qsTr("Copy files between approved paired computers")
                    font.pointSize: 12
                    checked: StreamingPreferences.fileClipboard
                    onCheckedChanged: StreamingPreferences.fileClipboard = checked
                    ToolTip.delay: 1000
                    ToolTip.timeout: 10000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Copying files during a stream exchanges metadata first and transfers bytes on demand when you Paste into Finder or the host file manager. Requires separate host approval and clipboard/file permissions. Folders and Cut are unsupported.")
                }

                Label {
                    width: parent.width
                    leftPadding: sdsFileClipboardCheck.indicator ? (sdsFileClipboardCheck.leftPadding + sdsFileClipboardCheck.indicator.width + sdsFileClipboardCheck.spacing) : 32
                    visible: SystemProperties.isDarwin && !sdsFileClipboardCheck.enabled
                    text: qsTr("Requires both Clipboard sharing and File transfer to be enabled.")
                    font.pointSize: 9
                    color: window.theme.textSecondary
                    wrapMode: Text.Wrap
                }
            }
        }

        SettingsGroupBox {
            id: advancedSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("Advanced Settings")

            Column {
                anchors.fill: parent
                spacing: 5

                InlineNoticeBanner {
                    width: parent.width
                    visible: StreamingPreferences.enableLosslessMode
                    severity: "info"
                    text: qsTr("Video decoder, codec, renderer, and bitrate limit are bypassed globally while Bit-Exact Lossless mode is active.")
                    actionText: qsTr("Switch to Standard mode")
                    onActionTriggered: {
                        var prevYuv444 = StreamingPreferences.enableYUV444
                        StreamingPreferences.setVideoMode(StreamingPreferences.VM_STANDARD)
                        if (StreamingPreferences.enableYUV444 !== prevYuv444 && StreamingPreferences.autoAdjustBitrate) {
                            StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                      StreamingPreferences.height,
                                                                                                      StreamingPreferences.fps,
                                                                                                      StreamingPreferences.enableYUV444)
                            slider.value = StreamingPreferences.bitrateKbps
                        }
                    }
                }

                Rectangle {
                    id: advancedLossyDisclosureHeader
                    width: parent.width
                    height: advancedLossyDisclosureLabel.implicitHeight + 8
                    visible: StreamingPreferences.enableLosslessMode
                    focus: true
                    activeFocusOnTab: true
                    radius: 4
                    color: activeFocus ? window.theme.bgHover : "transparent"
                    border.width: activeFocus ? 1 : 0
                    border.color: window.theme.accent

                    Label {
                        id: advancedLossyDisclosureLabel
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.leftMargin: 4
                        textFormat: Text.PlainText
                        text: (settingsPage.showLossyDefaultsInLossless ? "▾ " : "▸ ") +
                              (settingsPage.hasPerPcLossyOverrides
                               ? qsTr("Lossy defaults for per-PC overrides (Active on paired PCs)")
                               : qsTr("Lossy defaults for per-PC overrides"))
                        font.pointSize: 10
                        color: window.theme.accent
                    }

                    Keys.onSpacePressed: settingsPage.toggleLossyDefaultsDisclosure()
                    Keys.onReturnPressed: settingsPage.toggleLossyDefaultsDisclosure()
                    Keys.onEnterPressed: settingsPage.toggleLossyDefaultsDisclosure()

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            advancedLossyDisclosureHeader.forceActiveFocus(Qt.MouseFocusReason)
                            settingsPage.toggleLossyDefaultsDisclosure()
                        }
                    }
                }

                Column {
                    width: parent.width
                    spacing: 5
                    visible: !StreamingPreferences.enableLosslessMode || settingsPage.showLossyDefaultsInLossless
                    enabled: !StreamingPreferences.enableLosslessMode || settingsPage.showLossyDefaultsInLossless
                    opacity: enabled ? 1.0 : 0.45

                    Label {
                        width: parent.width
                        id: resVDSTitle
                        text: qsTr("Video decoder")
                        font.pointSize: 12
                        wrapMode: Text.Wrap
                    }

                    AutoResizingComboBox {
                        id: decoderComboBox
                        textRole: "text"
                        enabledRole: "itemEnabled"

                        readonly property bool avsbdlActive: SystemProperties.isDarwin &&
                                                             StreamingPreferences.rendererSelection === StreamingPreferences.RS_AVSBDL

                        function buildModel() {
                            var disableSw = avsbdlActive
                            return [
                                { text: qsTr("Automatic (Recommended)"), val: StreamingPreferences.VDS_AUTO, itemEnabled: true },
                                {
                                    text: disableSw
                                          ? qsTr("Force software decoding (Unavailable with AVSampleBufferDisplayLayer)")
                                          : qsTr("Force software decoding"),
                                    val: StreamingPreferences.VDS_FORCE_SOFTWARE,
                                    itemEnabled: !disableSw
                                },
                                { text: qsTr("Force hardware decoding"), val: StreamingPreferences.VDS_FORCE_HARDWARE, itemEnabled: true }
                            ]
                        }

                        function syncIndex() {
                            var saved_vds = StreamingPreferences.videoDecoderSelection
                            for (var i = 0; i < model.length; i++) {
                                if (saved_vds === model[i].val) {
                                    currentIndex = i
                                    recalculateWidth()
                                    return
                                }
                            }
                            currentIndex = 0
                            recalculateWidth()
                        }

                        function reinitialize() {
                            model = buildModel()
                            syncIndex()
                        }

                        Component.onCompleted: {
                            reinitialize()
                            languageChanged.connect(reinitialize)
                        }

                        Connections {
                            target: StreamingPreferences
                            function onVideoDecoderSelectionChanged() { decoderComboBox.reinitialize() }
                            function onRendererSelectionChanged() { decoderComboBox.reinitialize() }
                        }

                        onActivated: function(idx) {
                            var targetIdx = (idx !== undefined) ? idx : currentIndex
                            if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                return
                            }
                            if (enabled && currentIndex >= 0 && currentIndex < model.length) {
                                var chosen = model[currentIndex].val
                                if (chosen === StreamingPreferences.VDS_FORCE_SOFTWARE &&
                                    SystemProperties.isDarwin &&
                                    StreamingPreferences.rendererSelection === StreamingPreferences.RS_AVSBDL) {
                                    StreamingPreferences.rendererSelection = StreamingPreferences.RS_AUTO
                                }
                                StreamingPreferences.videoDecoderSelection = chosen
                            }
                        }
                    }

                    Label {
                        width: parent.width
                        visible: decoderComboBox.avsbdlActive
                        textFormat: Text.PlainText
                        text: qsTr("Force software decoding is disabled while Renderer is set to AVSampleBufferDisplayLayer, which requires hardware VideoToolbox decoding.")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        visible: settingsPage.perPcCount("videoDecoder") > 0
                        textFormat: Text.PlainText
                        text: settingsPage.perPcBadgeText("videoDecoder")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        id: resVCCTitle
                        text: qsTr("Video codec")
                        font.pointSize: 12
                        wrapMode: Text.Wrap
                    }

                    AutoResizingComboBox {
                        id: codecComboBox
                        textRole: "text"
                        enabledRole: "itemEnabled"

                        readonly property bool hdrDisablesH264: !StreamingPreferences.enableLosslessMode &&
                                                                StreamingPreferences.enableHdr

                        function buildModel() {
                            return [
                                { text: qsTr("Automatic (Recommended)"), val: StreamingPreferences.VCC_AUTO, itemEnabled: true },
                                {
                                    text: hdrDisablesH264 ? qsTr("H.264 (Unavailable with 10-bit HDR)") : qsTr("H.264"),
                                    val: StreamingPreferences.VCC_FORCE_H264,
                                    itemEnabled: !hdrDisablesH264
                                },
                                { text: qsTr("HEVC (H.265)"), val: StreamingPreferences.VCC_FORCE_HEVC, itemEnabled: true },
                                { text: qsTr("AV1"), val: StreamingPreferences.VCC_FORCE_AV1, itemEnabled: true }
                            ]
                        }

                        function syncIndex() {
                            if (hdrDisablesH264 &&
                                StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_H264) {
                                StreamingPreferences.videoCodecConfig = StreamingPreferences.VCC_AUTO
                            }
                            var saved_vcc = StreamingPreferences.videoCodecConfig
                            for (var i = 0; i < model.length; i++) {
                                if (saved_vcc === model[i].val) {
                                    currentIndex = i
                                    recalculateWidth()
                                    return
                                }
                            }
                            currentIndex = 0
                            recalculateWidth()
                        }

                        function reinitialize() {
                            model = buildModel()
                            syncIndex()
                        }

                        Component.onCompleted: {
                            reinitialize()
                            languageChanged.connect(reinitialize)
                        }

                        Connections {
                            target: StreamingPreferences
                            function onVideoCodecConfigChanged() { codecComboBox.reinitialize() }
                            function onEnableHdrChanged() { codecComboBox.reinitialize() }
                            function onEnableLosslessModeChanged() { codecComboBox.reinitialize() }
                        }

                        onActivated: function(idx) {
                            var targetIdx = (idx !== undefined) ? idx : currentIndex
                            if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                return
                            }
                            if (enabled && currentIndex >= 0 && currentIndex < model.length) {
                                StreamingPreferences.videoCodecConfig = model[currentIndex].val
                            }
                        }
                    }

                    Label {
                        width: parent.width
                        visible: codecComboBox.hdrDisablesH264
                        textFormat: Text.PlainText
                        text: qsTr("H.264 is disabled while 10-bit HDR is active because H.264 only supports 8-bit SDR.")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        visible: settingsPage.perPcCount("videoCodec") > 0
                        textFormat: Text.PlainText
                        text: settingsPage.perPcBadgeText("videoCodec")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        id: rendererTitle
                        text: qsTr("Renderer")
                        font.pointSize: 12
                        wrapMode: Text.Wrap
                        visible: SystemProperties.isDarwin
                    }

                    AutoResizingComboBox {
                        id: rendererComboBox
                        visible: SystemProperties.isDarwin
                        textRole: "text"
                        enabledRole: "itemEnabled"

                        readonly property bool swDisablesAvsbdl: SystemProperties.isDarwin &&
                                                                 StreamingPreferences.videoDecoderSelection === StreamingPreferences.VDS_FORCE_SOFTWARE

                        function buildModel() {
                            return [
                                { text: qsTr("Automatic (Recommended)"), val: StreamingPreferences.RS_AUTO, itemEnabled: true },
                                { text: "Vulkan", val: StreamingPreferences.RS_VULKAN, itemEnabled: true },
                                { text: "Metal", val: StreamingPreferences.RS_METAL, itemEnabled: true },
                                {
                                    text: swDisablesAvsbdl
                                          ? qsTr("AVSampleBufferDisplayLayer (Requires hardware decoding)")
                                          : "AVSampleBufferDisplayLayer",
                                    val: StreamingPreferences.RS_AVSBDL,
                                    itemEnabled: !swDisablesAvsbdl
                                }
                            ]
                        }

                        function syncIndex() {
                            if (!visible) {
                                return
                            }
                            if (swDisablesAvsbdl &&
                                StreamingPreferences.rendererSelection === StreamingPreferences.RS_AVSBDL) {
                                StreamingPreferences.rendererSelection = StreamingPreferences.RS_AUTO
                            }
                            var saved_rs = StreamingPreferences.rendererSelection
                            for (var i = 0; i < model.length; i++) {
                                if (saved_rs === model[i].val) {
                                    currentIndex = i
                                    recalculateWidth()
                                    return
                                }
                            }
                            currentIndex = 0
                            recalculateWidth()
                        }

                        function reinitialize() {
                            if (!visible) {
                                return
                            }
                            model = buildModel()
                            syncIndex()
                        }

                        Component.onCompleted: {
                            reinitialize()
                            languageChanged.connect(reinitialize)
                        }

                        Connections {
                            target: StreamingPreferences
                            function onRendererSelectionChanged() { rendererComboBox.reinitialize() }
                            function onVideoDecoderSelectionChanged() { rendererComboBox.reinitialize() }
                        }

                        onActivated: function(idx) {
                            var targetIdx = (idx !== undefined) ? idx : currentIndex
                            if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                return
                            }
                            if (currentIndex >= 0 && currentIndex < model.length) {
                                var chosen = model[currentIndex].val
                                if (chosen === StreamingPreferences.RS_AVSBDL &&
                                    StreamingPreferences.videoDecoderSelection === StreamingPreferences.VDS_FORCE_SOFTWARE) {
                                    StreamingPreferences.videoDecoderSelection = StreamingPreferences.VDS_AUTO
                                }
                                StreamingPreferences.rendererSelection = chosen
                            }
                        }
                    }

                    Label {
                        width: parent.width
                        visible: SystemProperties.isDarwin && rendererComboBox.swDisablesAvsbdl
                        textFormat: Text.PlainText
                        text: qsTr("AVSampleBufferDisplayLayer is disabled while Force software decoding is active because it requires hardware VideoToolbox decoding.")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    Label {
                        width: parent.width
                        visible: SystemProperties.isDarwin && settingsPage.perPcCount("renderer") > 0
                        textFormat: Text.PlainText
                        text: settingsPage.perPcBadgeText("renderer")
                        font.pointSize: 9
                        color: window.theme.infoText
                        wrapMode: Text.Wrap
                    }

                    CheckBox {
                        id: unlockBitrate
                        hoverEnabled: true
                        width: parent.width
                        text: qsTr("Unlock bitrate limit (Experimental)")
                        font.pointSize: 12

                        checked: StreamingPreferences.unlockBitrate
                        onCheckedChanged: {
                            StreamingPreferences.unlockBitrate = checked
                            StreamingPreferences.bitrateKbps = Math.min(StreamingPreferences.bitrateKbps, slider.to)
                            slider.value = StreamingPreferences.bitrateKbps
                        }

                        ToolTip.delay: 1000
                        ToolTip.timeout: 5000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("This unlocks extremely high video bitrates for use with Sunshine hosts. It should only be used when streaming over an Ethernet LAN connection.")
                    }
                }

                CheckBox {
                    id: enableMdns
                    width: parent.width
                    text: qsTr("Automatically find PCs on the local network (Recommended)")
                    font.pointSize: 12
                    checked: StreamingPreferences.enableMdns
                    onCheckedChanged: {
                        // This is called on init, so only do the work if we've
                        // actually changed the value.
                        if (StreamingPreferences.enableMdns != checked) {
                            StreamingPreferences.enableMdns = checked

                            // Restart polling so the mDNS change takes effect
                            if (window.pollingActive) {
                                ComputerManager.stopPollingAsync()
                                ComputerManager.startPolling()
                            }
                        }
                    }
                }

                CheckBox {
                    id: showPerformanceOverlay
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Show performance stats while streaming")
                    font.pointSize: 12
                    checked: StreamingPreferences.showPerformanceOverlay
                    onCheckedChanged: {
                        StreamingPreferences.showPerformanceOverlay = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Display real-time stream performance information while streaming.") + "\n\n" +
                                  qsTr("You can toggle it at any time while streaming using Ctrl+Alt+Shift+S or Select+L1+R1+X.") + "\n\n" +
                                  qsTr("The performance overlay is not supported on Steam Link or Raspberry Pi.")
                }
            }
        }

        SettingsGroupBox {
            id: aboutGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            title: qsTr("About")

            Column {
                anchors.fill: parent
                spacing: 4

                Label {
                    id: settingsVersionLabel
                    width: parent.width
                    textFormat: Text.PlainText
                    text: qsTr("Version %1").arg(SystemProperties.versionString)
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                Label {
                    id: settingsBuildCommitLabel
                    width: parent.width
                    visible: SystemProperties.buildCommit !== ""
                    textFormat: Text.PlainText
                    text: qsTr("Build commit: %1").arg(SystemProperties.buildCommit)
                    font.pointSize: 10
                    color: window.theme.textSecondary
                    wrapMode: Text.Wrap
                }
            }
        }
    }
}
