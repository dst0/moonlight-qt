import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3
import QtQuick.Window 2.2
import QtQuick.Controls.Material 2.2

import ComputerManager 1.0
import StreamingPreferences 1.0
import StreamSessionManager 1.0
import UpdateManager 1.0
import SystemProperties 1.0
import SdlGamepadKeyNavigation 1.0

ApplicationWindow {
    property bool pollingActive: false
    property bool forceCloseConfirmed: false

    // Set by SettingsView to force the back operation to pop all
    // pages except the initial view. This is required when doing
    // a retranslate() because AppView breaks for some reason.
    property bool clearOnBack: false

    id: window
    width: 1280
    height: 600

    // Clean Light / Dark design system tokens following OS appearance
    readonly property QtObject theme: QtObject {
        readonly property bool isDark: SystemProperties.systemDarkMode
        readonly property color bgMain: isDark ? "#17181c" : "#fafafa"
        readonly property color bgHeader: isDark ? "#1d2026" : "#f2f4f7"
        readonly property color bgSurface: isDark ? "#22252c" : "#ffffff"
        readonly property color bgHover: isDark ? "#2b303a" : "#eaeef2"
        readonly property color bgSelected: isDark ? "#1f3552" : "#ddf4ff"
        readonly property color border: isDark ? "#343b46" : "#d0d7de"
        readonly property color textPrimary: isDark ? "#eef1f6" : "#1f2328"
        readonly property color textSecondary: isDark ? "#9aa4b2" : "#59636e"
        readonly property color accent: isDark ? "#58a6ff" : "#0969da"
        readonly property color accentHoverBg: isDark ? "#243b55" : "#dbeafe"
        readonly property color infoText: isDark ? "#79c0ff" : "#0550ae"
        readonly property color warningText: isDark ? "#e5a93c" : "#9a6700"
        readonly property color dangerText: isDark ? "#f85149" : "#cf222f"
        readonly property color successText: isDark ? "#3fb950" : "#1a7f37"
    }

    function tintedUrl(colorVal, resPath) {
        var hex = ("" + colorVal).replace("#", "")
        if (hex.length === 8) {
            hex = hex.substring(2)
        }
        var cleanPath = resPath.indexOf("qrc:/") === 0 ? resPath.substring(5) : resPath
        return "image://tinted/" + hex + "/" + cleanPath
    }

    Material.theme: theme.isDark ? Material.Dark : Material.Light
    Material.background: theme.bgMain
    Material.foreground: theme.textPrimary
    Material.accent: theme.accent
    Material.primary: theme.bgHeader
    Material.elevation: 0

    Component {
        id: styledToolTipBgComponent
        Rectangle {
            radius: 8
            color: window.theme.isDark ? "#2d333b" : "#24292f"
            border.width: 1
            border.color: window.theme.isDark ? "#444c56" : "#343b46"
        }
    }

    // Tool tips show host-provided names: render them as plain text, never as markup
    Component {
        id: plainToolTipTextComponent
        Text {
            property var tipControl: null
            text: tipControl ? tipControl.text : ""
            textFormat: Text.PlainText
            font: tipControl ? tipControl.font : Qt.application.font
            color: "#f0f6fc"
            wrapMode: Text.Wrap
        }
    }

    function applyToolTipStyle(tip) {
        if (!tip) {
            return
        }
        tip.Material.theme = Material.Dark
        tip.Material.foreground = "#f0f6fc"
        tip.padding = 10
        tip.horizontalPadding = 12
        tip.background = styledToolTipBgComponent.createObject(tip)
        tip.contentItem = plainToolTipTextComponent.createObject(tip, { tipControl: tip })
    }

    // This function runs prior to creation of the initial StackView item
    function doEarlyInit() {
        SdlGamepadKeyNavigation.enable()
    }

    function updateWindowTitleForPc(pcName) {
        if (isGuiLaunch) {
            return
        }
        var formatted = StreamSessionManager.formatWindowTitle(pcName)
        if (formatted.length > 0) {
            window.title = formatted
        }
    }

    function handleRestartingForClientUpdate() {
        forceCloseConfirmed = true
        StreamSessionManager.stopAllStreams()
        Qt.quit()
    }

    Component.onCompleted: {
        applyToolTipStyle(ToolTip.toolTip)

        if (!isGuiLaunch && initialWindowTitle.length > 0) {
            window.title = initialWindowTitle
        }

        // Show the window according to the user's preferences
        if (!isGuiLaunch) {
            window.width = 640
            window.height = 240
            window.show()
        } else if (SystemProperties.hasDesktopEnvironment) {
            if (StreamingPreferences.uiDisplayMode == StreamingPreferences.UI_MAXIMIZED) {
                window.showMaximized()
            }
            else if (StreamingPreferences.uiDisplayMode == StreamingPreferences.UI_FULLSCREEN) {
                window.showFullScreen()
            }
            else {
                window.show()
            }
        } else {
            window.showFullScreen()
        }

        if (isGuiLaunch) {
            StreamSessionManager.setComputerManager(ComputerManager)
            UpdateManager.setComputerManager(ComputerManager)
            UpdateManager.restartingForClientUpdate.connect(window.handleRestartingForClientUpdate)
            if (UpdateManager.installerAvailable) {
                startupUpdateCheckTimer.start()
            }

            if (ComputerManager.rotatedLegacyPairedHostCount > 0) {
                legacyIdentityRotatedDialog.open()
            }

            // Display any modal dialogs for configuration warnings
            if (StreamingPreferences.configurationWarnings) {
                if (SystemProperties.isWow64) {
                    wow64Dialog.open()
                }

                // Hardware acceleration and unmapped gamepads are checked asynchronously
                SystemProperties.hasHardwareAccelerationChanged.connect(hasHardwareAccelerationChanged)
                SystemProperties.unmappedGamepadsChanged.connect(hasUnmappedGamepadsChanged)
            }

            // We still need to load the remaining properties even if config warnings are disabled,
            // since some of them are used by the SettingsView to enable/disable certain options.
            SystemProperties.startAsyncLoad()
        }
    }

    Component.onDestruction: {
        if (isGuiLaunch) {
            UpdateManager.restartingForClientUpdate.disconnect(window.handleRestartingForClientUpdate)
        }
    }

    function hasHardwareAccelerationChanged() {
        if (!SystemProperties.hasHardwareAcceleration && StreamingPreferences.videoDecoderSelection !== StreamingPreferences.VDS_FORCE_SOFTWARE) {
            if (SystemProperties.isRunningXWayland) {
                xWaylandDialog.open()
            }
            else {
                noHwDecoderDialog.open()
            }
        }
    }

    function hasUnmappedGamepadsChanged() {
        if (SystemProperties.unmappedGamepads) {
            unmappedGamepadDialog.unmappedGamepads = SystemProperties.unmappedGamepads
            unmappedGamepadDialog.open()
        }
    }

    // It would be better to use TextMetrics here, but it always lays out
    // the text slightly more compactly than real Text does in ToolTip,
    // causing unexpected line breaks to be inserted
    Text {
        id: tooltipTextLayoutHelper
        visible: false
        font: ToolTip.toolTip.font
        textFormat: Text.PlainText
        text: ToolTip.toolTip.text
    }

    // This configures the maximum width of the singleton attached QML ToolTip. If left unconstrained,
    // it will never insert a line break and just extend on forever.
    ToolTip.toolTip.contentWidth: Math.min(tooltipTextLayoutHelper.width, 400)

    function goBack() {
        if (clearOnBack) {
            // Pop all items except the first one
            stackView.pop(null)
            clearOnBack = false
        }
        else {
            stackView.pop()
        }
    }

    StackView {
        id: stackView
        anchors.fill: parent
        focus: true

        Component.onCompleted: {
            // Perform our early initialization before constructing
            // the initial view and pushing it to the StackView
            doEarlyInit()
            push(initialView)
        }

        onCurrentItemChanged: {
            // Ensure focus travels to the next view when going back
            if (currentItem) {
                currentItem.forceActiveFocus()
            }
        }

        Keys.onEscapePressed: {
            if (depth > 1) {
                goBack()
            }
            else {
                quitConfirmationDialog.open()
            }
        }

        Keys.onBackPressed: {
            if (depth > 1) {
                goBack()
            }
            else {
                quitConfirmationDialog.open()
            }
        }

        Keys.onMenuPressed: {
            settingsButton.clicked()
        }

        // This is a keypress we've reserved for letting the
        // SdlGamepadKeyNavigation object tell us to show settings
        // when Menu is consumed by a focused control.
        Keys.onHangupPressed: {
            settingsButton.clicked()
        }
    }

    // This timer keeps us polling for 5 minutes of inactivity
    // to allow the user to work with Moonlight on a second display
    // while dealing with configuration issues. This will ensure
    // machines come online even if the input focus isn't on Moonlight.
    Timer {
        id: inactivityTimer
        interval: 5 * 60000
        onTriggered: {
            if (!active && pollingActive) {
                ComputerManager.stopPollingAsync()
                pollingActive = false
            }
        }
    }

    onVisibleChanged: {
        // Polling is only managed from the window for a normal GUI launch;
        // CLI commands (stream/quit/pair) manage it via the ComputerSeeker.
        if (isGuiLaunch) {
            // When we become invisible while streaming is going on,
            // stop polling immediately.
            if (!visible) {
                inactivityTimer.stop()

                if (pollingActive) {
                    ComputerManager.stopPollingAsync()
                    pollingActive = false
                }
            }
            else if (active) {
                // When we become visible and active again, start polling
                inactivityTimer.stop()

                // Restart polling if it was stopped
                if (!pollingActive) {
                    ComputerManager.startPolling()
                    pollingActive = true
                }
            }
        }

        // Poll for gamepad input only when the window is in focus
        SdlGamepadKeyNavigation.notifyWindowFocus(visible && active)
    }

    onActiveChanged: {
        // Polling is only managed from the window for a normal GUI launch;
        // CLI commands (stream/quit/pair) manage it via the ComputerSeeker.
        if (isGuiLaunch) {
            if (active) {
                // Stop the inactivity timer
                inactivityTimer.stop()

                // Restart polling if it was stopped
                if (!pollingActive) {
                    ComputerManager.startPolling()
                    pollingActive = true
                }
            }
            else {
                // Start the inactivity timer to stop polling
                // if focus does not return within a few minutes.
                inactivityTimer.restart()
            }
        }

        // Poll for gamepad input only when the window is in focus
        SdlGamepadKeyNavigation.notifyWindowFocus(visible && active)
    }

    function navigateTo(url, objectType)
    {
        var existingItem = stackView.find(function(item, index) {
            return item instanceof objectType
        })

        if (existingItem !== null) {
            // Pop to the existing item
            stackView.pop(existingItem)
        }
        else {
            // Create a new item
            stackView.push(url)
        }
    }

    header: ToolBar {
        id: toolBar
        height: 56
        Material.elevation: 0
        background: Rectangle {
            color: window.theme.bgHeader
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: window.theme.border
            }
        }

        Label {
            id: titleLabel
            visible: toolBar.width > 700
            anchors.fill: parent
            textFormat: Text.PlainText
            text: stackView.currentItem ? stackView.currentItem.objectName : ""
            color: window.theme.textPrimary
            font.pointSize: 18
            font.weight: Font.DemiBold
            elide: Label.ElideRight
            horizontalAlignment: Qt.AlignHCenter
            verticalAlignment: Qt.AlignVCenter
        }

        RowLayout {
            spacing: 10
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.fill: parent

            NavigableToolButton {
                // Only make the button visible if the user has navigated somewhere.
                visible: stackView.depth > 1

                iconSource: "qrc:/res/arrow_left.svg"

                onClicked: goBack()

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            // This label will appear when the window gets too small and
            // we need to ensure the toolbar controls don't collide
            Label {
                id: titleRowLabel
                font.pointSize: titleLabel.font.pointSize
                font.weight: titleLabel.font.weight
                color: window.theme.textPrimary
                elide: Label.ElideRight
                horizontalAlignment: Qt.AlignHCenter
                verticalAlignment: Qt.AlignVCenter
                Layout.fillWidth: true

                // We need this label to always be visible so it can occupy
                // the remaining space in the RowLayout. To "hide" it, we
                // just set the text to empty string.
                textFormat: Text.PlainText
                text: !titleLabel.visible && stackView.currentItem ? stackView.currentItem.objectName : ""
            }

            Label {
                id: versionLabel
                visible: stackView.currentItem instanceof SettingsView
                textFormat: Text.PlainText
                text: SystemProperties.buildCommit
                      ? qsTr("Version %1 (%2)").arg(SystemProperties.versionString).arg(SystemProperties.buildCommit)
                      : qsTr("Version %1").arg(SystemProperties.versionString)
                color: window.theme.textSecondary
                font.pointSize: 11
                horizontalAlignment: Qt.AlignRight
                verticalAlignment: Qt.AlignVCenter
            }

            Rectangle {
                id: activeStreamsPill
                visible: isGuiLaunch && StreamSessionManager.activeStreamCount > 0
                radius: 12
                color: window.theme.accentHoverBg
                border.width: 1
                border.color: window.theme.accent
                implicitWidth: activeStreamsLabel.implicitWidth + 18
                implicitHeight: activeStreamsLabel.implicitHeight + 8

                readonly property var clientTotal: StreamSessionManager.metricsRevision >= 0
                                                   ? StreamSessionManager.totalClientMetrics
                                                   : null

                function formatPct(val) {
                    return (val === undefined || val === null || val < 0) ? "—" : Math.round(val) + "%"
                }

                function formatMem(bytes) {
                    if (bytes === undefined || bytes === null || bytes < 0) {
                        return "—"
                    }
                    if (bytes >= 1073741824) {
                        return (bytes / 1073741824).toFixed(1) + "G"
                    }
                    return Math.round(bytes / 1048576) + "M"
                }

                Label {
                    id: activeStreamsLabel
                    anchors.centerIn: parent
                    textFormat: Text.PlainText
                    text: qsTr("%1 active stream(s)").arg(StreamSessionManager.activeStreamCount)
                    color: window.theme.accent
                    font.pointSize: 10
                    font.weight: Font.DemiBold
                }

                MouseArea {
                    id: activeStreamsHover
                    anchors.fill: parent
                    hoverEnabled: true
                    acceptedButtons: Qt.NoButton
                }

                ToolTip.delay: 300
                ToolTip.timeout: 6000
                ToolTip.visible: activeStreamsHover.containsMouse
                ToolTip.text: clientTotal
                              ? qsTr("Moonlight clients total — CPU: %1 · GPU: %2 · RAM: %3 · VRAM: %4")
                                    .arg(formatPct(clientTotal.clientCpu))
                                    .arg(formatPct(clientTotal.clientGpu))
                                    .arg(formatMem(clientTotal.clientRamBytes))
                                    .arg(formatMem(clientTotal.clientVramBytes))
                              : ""
            }

            NavigableToolButton {
                id: addPcButton
                visible: stackView.currentItem instanceof PcView

                iconSource:  "qrc:/res/ic_add_to_queue_white_48px.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Add PC manually") + (newPcShortcut.nativeText ? (" ("+newPcShortcut.nativeText+")") : "")

                Shortcut {
                    id: newPcShortcut
                    sequence: StandardKey.New
                    onActivated: addPcButton.clicked()
                }

                onClicked: {
                    addPcDialog.open()
                }

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                id: helpButton
                visible: SystemProperties.hasBrowser

                iconSource: "qrc:/res/question_mark.svg"

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Help") + (helpShortcut.nativeText ? (" ("+helpShortcut.nativeText+")") : "")

                Shortcut {
                    id: helpShortcut
                    sequence: StandardKey.HelpContents
                    onActivated: helpButton.clicked()
                }

                // TODO need to make sure browser is brought to foreground.
                onClicked: Qt.openUrlExternally("https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide");

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                // TODO: Implement gamepad mapping then unhide this button
                visible: false

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Gamepad Mapper")

                iconSource: "qrc:/res/ic_videogame_asset_white_48px.svg"

                onClicked: navigateTo("qrc:/gui/GamepadMapper.qml", GamepadMapper)

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }
            }

            NavigableToolButton {
                id: updatesButton
                visible: isGuiLaunch

                iconSource: "qrc:/res/updates.svg"

                onClicked: {
                    if (isGuiLaunch && fleetUpdateDialogLoader.item) {
                        fleetUpdateDialogLoader.item.open()
                    }
                }

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: (isGuiLaunch && UpdateManager.updateAvailable)
                              ? qsTr("Updates available (Hosts / Client)")
                              : qsTr("Fleet Updates")

                Rectangle {
                    visible: isGuiLaunch && UpdateManager.updateAvailable && !UpdateManager.updating
                    width: 8
                    height: 8
                    radius: 4
                    anchors.top: parent.top
                    anchors.right: parent.right
                    anchors.topMargin: 8
                    anchors.rightMargin: 8
                    color: (typeof window !== "undefined" && window.theme) ? window.theme.accent : "#0969da"
                }
            }

            NavigableToolButton {
                id: settingsButton

                iconSource:  "qrc:/res/settings.svg"

                onClicked: navigateTo("qrc:/gui/SettingsView.qml", SettingsView)

                Keys.onDownPressed: {
                    stackView.currentItem.forceActiveFocus(Qt.TabFocus)
                }

                Shortcut {
                    id: settingsShortcut
                    sequence: StandardKey.Preferences
                    onActivated: settingsButton.clicked()
                }

                ToolTip.delay: 1000
                ToolTip.timeout: 3000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Global Settings") + (settingsShortcut.nativeText ? (" ("+settingsShortcut.nativeText+")") : "")
            }
        }
    }

    Timer {
        id: startupUpdateCheckTimer
        interval: 900
        repeat: false
        onTriggered: if (isGuiLaunch) UpdateManager.checkForUpdates()
    }

    Loader {
        id: fleetUpdateDialogLoader
        active: isGuiLaunch
        sourceComponent: FleetUpdateDialog {
            extraActiveStream: StreamSessionManager.activeStreamCount > 0
        }
    }

    ErrorMessageDialog {
        id: noHwDecoderDialog
        text: qsTr("No functioning hardware accelerated video decoder was detected by Moonlight. " +
                   "Your streaming performance may be severely degraded in this configuration.")
        helpText: qsTr("Click the Help button for more information on solving this problem.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Fixing-Hardware-Decoding-Problems"
    }

    ErrorMessageDialog {
        id: xWaylandDialog
        text: qsTr("Hardware acceleration doesn't work on XWayland. Continuing on XWayland may result in poor streaming performance. " +
                   "Try running with QT_QPA_PLATFORM=wayland or switch to X11.")
        helpText: qsTr("Click the Help button for more information.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Fixing-Hardware-Decoding-Problems"
    }

    NavigableMessageDialog {
        id: wow64Dialog
        standardButtons: Dialog.Ok | Dialog.Cancel
        text: qsTr("This version of Moonlight isn't optimized for your PC. Please download the '%1' version of Moonlight for the best streaming performance.").arg(SystemProperties.friendlyNativeArchName)
        onAccepted: {
            Qt.openUrlExternally("https://github.com/moonlight-stream/moonlight-qt/releases");
        }
    }

    NavigableMessageDialog {
        id: legacyIdentityRotatedDialog
        standardButtons: Dialog.Ok
        imageSrc: window.tintedUrl(window.theme.warningText, "res/baseline-warning-24px.svg")
        text: ComputerManager.rotatedLegacyPairedHostCount === 1
            ? qsTr("Moonlight upgraded its client certificate to CNSA 2.0 (ECDSA P-384) and cleared 1 legacy host pairing. Please re-pair your host PC once via the Sunshine Web UI.")
            : qsTr("Moonlight upgraded its client certificate to CNSA 2.0 (ECDSA P-384) and cleared %1 legacy host pairings. Please re-pair your host PCs once via the Sunshine Web UI.").arg(ComputerManager.rotatedLegacyPairedHostCount)
    }

    ErrorMessageDialog {
        id: unmappedGamepadDialog
        property string unmappedGamepads : ""
        text: qsTr("Moonlight detected gamepads without a mapping:") + "\n" + unmappedGamepads
        helpTextSeparator: "\n\n"
        helpText: qsTr("Click the Help button for information on how to map your gamepads.")
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Gamepad-Mapping"
    }

    onClosing: {
        if (isGuiLaunch && !forceCloseConfirmed &&
                (UpdateManager.updating || StreamSessionManager.activeStreamCount > 0)) {
            close.accepted = false
            if (UpdateManager.updating) {
                closeActiveUpdateDialog.open()
            } else {
                closeActiveStreamsDialog.open()
            }
        }
    }

    Connections {
        target: StreamSessionManager
        function onStreamLaunchFailed(computerName, errorMessage) {
            streamSegueErrorDialog.quitAfter = false
            streamSegueErrorDialog.text = qsTr("Failed to start stream for %1: %2").arg(computerName).arg(errorMessage)
            streamSegueErrorDialog.open()
        }
        function onStreamAlreadyRunning(computerName) {
            streamSegueErrorDialog.quitAfter = false
            streamSegueErrorDialog.text = qsTr("%1 is already streaming in another window.").arg(computerName)
            streamSegueErrorDialog.open()
        }
    }

    // This dialog appears when quitting via keyboard or gamepad button
    NavigableMessageDialog {
        id: quitConfirmationDialog
        standardButtons: Dialog.Yes | Dialog.No
        text: {
            if (isGuiLaunch && UpdateManager.updating && StreamSessionManager.activeStreamCount > 0) {
                return qsTr("Are you sure you want to quit? The active fleet update will be cancelled and %1 active stream window(s) will be disconnected.").arg(StreamSessionManager.activeStreamCount)
            }
            if (isGuiLaunch && UpdateManager.updating) {
                return qsTr("Are you sure you want to quit? The active fleet update will be cancelled.")
            }
            if (isGuiLaunch && StreamSessionManager.activeStreamCount > 0) {
                return qsTr("Are you sure you want to quit? %1 active stream window(s) will be disconnected.").arg(StreamSessionManager.activeStreamCount)
            }
            return qsTr("Are you sure you want to quit?")
        }
        // For keyboard/gamepad navigation
        onAccepted: {
            forceCloseConfirmed = true
            if (isGuiLaunch && UpdateManager.updating) {
                UpdateManager.cancelAndWaitForShutdown()
            }
            StreamSessionManager.stopAllStreams()
            Qt.quit()
        }
    }

    NavigableMessageDialog {
        id: closeActiveUpdateDialog
        standardButtons: Dialog.Yes | Dialog.No
        text: StreamSessionManager.activeStreamCount > 0
              ? qsTr("A fleet update is currently in progress and %1 active stream window(s) are running. Closing Moonlight will cancel the update and disconnect all streams. Quit anyway?").arg(StreamSessionManager.activeStreamCount)
              : qsTr("A fleet update is currently in progress. Closing Moonlight will cancel the update. Quit anyway?")
        onAccepted: {
            forceCloseConfirmed = true
            if (isGuiLaunch && UpdateManager.updating) {
                UpdateManager.cancelAndWaitForShutdown()
            }
            StreamSessionManager.stopAllStreams()
            Qt.quit()
        }
    }

    NavigableMessageDialog {
        id: closeActiveStreamsDialog
        standardButtons: Dialog.Yes | Dialog.No
        text: qsTr("%1 active stream window(s) are currently running. Closing Moonlight will disconnect all of them. Quit anyway?").arg(StreamSessionManager.activeStreamCount)
        onAccepted: {
            forceCloseConfirmed = true
            StreamSessionManager.stopAllStreams()
            Qt.quit()
        }
    }

    // HACK: This belongs in StreamSegue but keeping a dialog around after the parent
    // dies can trigger bugs in Qt 5.12 that cause the app to crash. For now, we will
    // host this dialog in a QML component that is never destroyed.
    //
    // To repro: Start a stream, cut the network connection to trigger the "Connection
    // terminated" dialog, wait until the app grid times out back to the PC grid, then
    // try to dismiss the dialog.
    ErrorMessageDialog {
        id: streamSegueErrorDialog

        property bool quitAfter: false

        onClosed: {
            if (quitAfter) {
                Qt.quit()
            }

            // StreamSegue assumes its dialog will be re-created each time we
            // start streaming, so fake it by wiping out the text each time.
            text = ""
        }
    }

    NavigableDialog {
        id: addPcDialog
        property string label: qsTr("Enter the IP address of your host PC:")

        standardButtons: Dialog.Ok | Dialog.Cancel

        onOpened: {
            // Force keyboard focus on the textbox so keyboard navigation works
            editText.forceActiveFocus()
        }

        onClosed: {
            editText.clear()
        }

        onAccepted: {
            if (editText.text) {
                ComputerManager.addNewHostManually(editText.text.trim())
            }
        }

        ColumnLayout {
            Label {
                textFormat: Text.PlainText
                text: addPcDialog.label
                font.bold: true
            }

            TextField {
                id: editText
                Layout.fillWidth: true
                focus: true

                Keys.onReturnPressed: {
                    addPcDialog.accept()
                }

                Keys.onEnterPressed: {
                    addPcDialog.accept()
                }
            }
        }
    }
}
