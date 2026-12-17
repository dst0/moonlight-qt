import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Layouts 1.3

import ComputerModel 1.0

import ComputerManager 1.0
import StreamingPreferences 1.0
import StreamSessionManager 1.0
import SystemProperties 1.0
import SdlGamepadKeyNavigation 1.0

CenteredGridView {
    property ComputerModel computerModel : createModel()

    id: pcGrid
    focus: true
    activeFocusOnTab: true
    topMargin: 20
    bottomMargin: 5
    cellWidth: 310; cellHeight: 330;
    objectName: qsTr("Computers")

    Component.onCompleted: {
        // Don't show any highlighted item until interacting with them.
        // We do this here instead of onActivated to avoid losing the user's
        // selection when backing out of a different page of the app.
        currentIndex = -1
    }

    // Note: Any initialization done here that is critical for streaming must
    // also be done in CliStartStreamSegue.qml, since this code does not run
    // for command-line initiated streams.
    StackView.onActivated: {
        // Setup signals on CM
        ComputerManager.computerAddCompleted.connect(addComplete)

        // Highlight the first item if a gamepad is connected
        if (currentIndex === -1 && SdlGamepadKeyNavigation.getConnectedGamepads() > 0) {
            currentIndex = 0
        }
    }

    StackView.onDeactivating: {
        ComputerManager.computerAddCompleted.disconnect(addComplete)
    }

    function pairingComplete(error)
    {
        // Close the PIN dialog
        pairDialog.close()

        // Display a failed dialog if we got an error
        if (error !== undefined) {
            errorDialog.text = error
            errorDialog.helpText = ""
            errorDialog.open()
        }
    }

    function addComplete(success, detectedPortBlocking)
    {
        if (!success) {
            errorDialog.text = qsTr("Unable to connect to the specified PC.")

            if (detectedPortBlocking) {
                errorDialog.text += "\n\n" + qsTr("This PC's Internet connection is blocking Moonlight. Streaming over the Internet may not work while connected to this network.")
            }
            else {
                errorDialog.helpText = qsTr("Click the Help button for possible solutions.")
            }

            errorDialog.open()
        }
    }

    function createModel()
    {
        var model = Qt.createQmlObject('import ComputerModel 1.0; ComputerModel {}', parent, '')
        model.initialize(ComputerManager)
        model.pairingCompleted.connect(pairingComplete)
        return model
    }

    Row {
        anchors.centerIn: parent
        spacing: 5
        visible: pcGrid.count === 0

        BusyIndicator {
            id: searchSpinner
            visible: StreamingPreferences.enableMdns
            running: visible
        }

        Label {
            height: searchSpinner.height
            elide: Label.ElideRight
            textFormat: Text.PlainText
            text: StreamingPreferences.enableMdns ? qsTr("Searching for compatible hosts on your local network...")
                                                  : qsTr("Automatic PC discovery is disabled. Add your PC manually.")
            font.pointSize: 20
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.Wrap
        }
    }

    model: computerModel

    delegate: NavigableItemDelegate {
        id: pcCardDelegate
        width: 300; height: 320;
        grid: pcGrid
        padding: 12

        property alias pcContextMenu : pcContextMenuLoader.item
        readonly property bool isStreamingLocally: model.uuid !== "" && StreamSessionManager.activeComputerUuids.indexOf(model.uuid) >= 0
        readonly property bool isStoppingLocally: isStreamingLocally && StreamSessionManager.stoppingComputerUuids.indexOf(model.uuid) >= 0
        readonly property var liveMetrics: (isStreamingLocally && StreamSessionManager.metricsRevision >= 0)
                                           ? StreamSessionManager.streamMetrics(model.uuid)
                                           : null

        function formatMetricPct(val) {
            if (val === undefined || val === null || val < 0) {
                return "—"
            }
            return Math.round(val) + "%"
        }

        function formatMetricMem(bytes) {
            if (bytes === undefined || bytes === null || bytes < 0) {
                return "—"
            }
            if (bytes >= 1073741824) {
                return (bytes / 1073741824).toFixed(1) + "G"
            }
            return Math.round(bytes / 1048576) + "M"
        }

        background: Rectangle {
            anchors.fill: parent
            anchors.margins: 8
            radius: 12
            color: (pcCardDelegate.hovered || pcCardDelegate.highlighted || liveMetricsHover.containsMouse)
                   ? window.theme.bgHover
                   : window.theme.bgSurface
            border.width: pcCardDelegate.highlighted ? 2 : 1
            border.color: pcCardDelegate.highlighted ? window.theme.accent : window.theme.border
        }

        Rectangle {
            id: localStreamBadge
            visible: pcCardDelegate.isStreamingLocally
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.margins: 14
            z: 2
            radius: 10
            color: pcCardDelegate.isStoppingLocally ? window.theme.dangerText : window.theme.successText
            width: Math.min(localStreamBadgeLabel.implicitWidth + 14, pcCardDelegate.width - 98)
            height: localStreamBadgeLabel.implicitHeight + 6

            Label {
                id: localStreamBadgeLabel
                anchors.fill: parent
                anchors.leftMargin: 7
                anchors.rightMargin: 7
                text: pcCardDelegate.isStoppingLocally ? qsTr("Disconnecting...") : qsTr("Streaming")
                textFormat: Text.PlainText
                color: "#ffffff"
                font.pointSize: 9
                font.weight: Font.DemiBold
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
        }

        ToolButton {
            id: disconnectStreamButton
            visible: pcCardDelegate.isStreamingLocally
            anchors.verticalCenter: localStreamBadge.verticalCenter
            anchors.left: localStreamBadge.right
            anchors.leftMargin: 6
            z: 2
            width: 24
            height: 24
            padding: 0
            focusPolicy: Qt.NoFocus

            contentItem: Label {
                text: "\u00D7"
                textFormat: Text.PlainText
                color: disconnectStreamButton.hovered ? "#ffffff" : window.theme.dangerText
                font.pointSize: 12
                font.weight: Font.Bold
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }

            background: Rectangle {
                radius: 12
                color: disconnectStreamButton.hovered
                       ? window.theme.dangerText
                       : (window.theme.isDark ? "#2d333b" : "#f3f4f6")
                border.width: 1
                border.color: disconnectStreamButton.hovered ? window.theme.dangerText : window.theme.border
            }

            onClicked: {
                disconnectStreamDialog.computerUuid = model.uuid
                disconnectStreamDialog.computerName = model.name
                disconnectStreamDialog.forceClose = pcCardDelegate.isStoppingLocally
                disconnectStreamDialog.open()
            }

            ToolTip.delay: 400
            ToolTip.timeout: 3000
            ToolTip.visible: hovered
            ToolTip.text: pcCardDelegate.isStoppingLocally ? qsTr("Force-close stream") : qsTr("Disconnect stream")
        }

        Image {
            id: pcIcon
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.top
            anchors.topMargin: pcCardDelegate.isStreamingLocally ? 38 : 28
            width: pcCardDelegate.isStreamingLocally ? 96 : 148
            height: pcCardDelegate.isStreamingLocally ? 96 : 148
            source: window.tintedUrl(model.online ? window.theme.textPrimary : window.theme.textSecondary,
                                     "res/desktop_windows-48px.svg")
            sourceSize {
                width: 148
                height: 148
            }
        }

        Image {
            // TODO: Tooltip
            id: stateIcon
            anchors.horizontalCenter: pcIcon.horizontalCenter
            anchors.verticalCenter: pcIcon.verticalCenter
            anchors.verticalCenterOffset: !model.online ? -14 : -12
            width: !model.online ? 54 : 50
            height: !model.online ? 54 : 50
            visible: !model.statusUnknown && (!model.online || !model.paired)
            source: window.tintedUrl(!model.online ? window.theme.warningText : window.theme.accent,
                                     !model.online ? "res/warning_FILL1_wght300_GRAD200_opsz24.svg" : "res/baseline-lock-24px.svg")
            sourceSize {
                width: !model.online ? 54 : 50
                height: !model.online ? 54 : 50
            }
        }

        BusyIndicator {
            id: statusUnknownSpinner
            anchors.horizontalCenter: pcIcon.horizontalCenter
            anchors.verticalCenter: pcIcon.verticalCenter
            anchors.verticalCenterOffset: -12
            width: 64
            height: 64
            visible: model.statusUnknown
            running: visible
        }

        Label {
            id: pcNameText
            textFormat: Text.PlainText
            text: model.name

            anchors.top: pcIcon.bottom
            anchors.topMargin: pcCardDelegate.isStreamingLocally ? 6 : 12
            anchors.bottom: pcCardDelegate.isStreamingLocally ? liveMetricsBox.top : parent.bottom
            anchors.bottomMargin: pcCardDelegate.isStreamingLocally ? 6 : 16
            anchors.left: parent.left
            anchors.leftMargin: 18
            anchors.right: parent.right
            anchors.rightMargin: 18
            color: model.online ? window.theme.textPrimary : window.theme.textSecondary
            font.pointSize: pcCardDelegate.isStreamingLocally ? 17 : 20
            font.weight: Font.Medium
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignTop
            wrapMode: Text.Wrap
            maximumLineCount: pcCardDelegate.isStreamingLocally ? 1 : 2
            elide: Text.ElideRight
        }

        Rectangle {
            id: liveMetricsBox
            visible: pcCardDelegate.isStreamingLocally
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.leftMargin: 16
            anchors.rightMargin: 16
            anchors.bottomMargin: 16
            height: liveMetricsColumn.implicitHeight + 12
            radius: 8
            color: window.theme.isDark ? "#1c2128" : "#f3f4f6"
            border.width: 1
            border.color: window.theme.border

            Column {
                id: liveMetricsColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: 8
                anchors.rightMargin: 8
                spacing: 3

                RowLayout {
                    width: parent.width
                    spacing: 4

                    Label {
                        id: clientMetricTitle
                        text: qsTr("Client")
                        color: window.theme.accent
                        font.pointSize: 8.5
                        font.weight: Font.DemiBold
                        Layout.minimumWidth: 34
                        Layout.maximumWidth: 58
                        elide: Text.ElideRight
                    }

                    Label {
                        readonly property var m: pcCardDelegate.liveMetrics
                        textFormat: Text.PlainText
                        text: m ? ("CPU " + pcCardDelegate.formatMetricPct(m.clientCpu)
                                   + " · GPU " + pcCardDelegate.formatMetricPct(m.clientGpu)
                                   + " · " + pcCardDelegate.formatMetricMem(m.clientRamBytes)
                                   + "/" + pcCardDelegate.formatMetricMem(m.clientVramBytes))
                                : "—"
                        color: window.theme.textPrimary
                        font.pointSize: 8.5
                        fontSizeMode: Text.HorizontalFit
                        minimumPointSize: 6
                        Layout.fillWidth: true
                        elide: Text.ElideNone
                        horizontalAlignment: Text.AlignRight
                    }
                }

                RowLayout {
                    width: parent.width
                    spacing: 4

                    Label {
                        text: qsTr("Host")
                        color: window.theme.successText
                        font.pointSize: 8.5
                        font.weight: Font.DemiBold
                        Layout.minimumWidth: 34
                        Layout.maximumWidth: 58
                        elide: Text.ElideRight
                    }

                    Label {
                        readonly property var m: pcCardDelegate.liveMetrics
                        textFormat: Text.PlainText
                        text: m ? ("CPU " + pcCardDelegate.formatMetricPct(m.hostCpu)
                                   + " · GPU " + pcCardDelegate.formatMetricPct(m.hostGpu)
                                   + " · " + pcCardDelegate.formatMetricMem(m.hostRamBytes)
                                   + "/" + pcCardDelegate.formatMetricMem(m.hostVramBytes))
                                : "—"
                        color: window.theme.textPrimary
                        font.pointSize: 8.5
                        fontSizeMode: Text.HorizontalFit
                        minimumPointSize: 6
                        Layout.fillWidth: true
                        elide: Text.ElideNone
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }

            MouseArea {
                id: liveMetricsHover
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.NoButton
            }

            ToolTip.delay: 300
            ToolTip.timeout: 6000
            ToolTip.visible: liveMetricsHover.containsMouse
            ToolTip.text: {
                var m = pcCardDelegate.liveMetrics
                if (!m) {
                    return ""
                }
                return qsTr("Process resource usage (CPU · GPU · RAM / VRAM)\nMoonlight (Client): CPU %1 · GPU %2 · RAM %3 · VRAM %4\nSunshine (Host): CPU %5 · GPU %6 · RAM %7 · VRAM %8")
                    .arg(pcCardDelegate.formatMetricPct(m.clientCpu))
                    .arg(pcCardDelegate.formatMetricPct(m.clientGpu))
                    .arg(pcCardDelegate.formatMetricMem(m.clientRamBytes))
                    .arg(pcCardDelegate.formatMetricMem(m.clientVramBytes))
                    .arg(pcCardDelegate.formatMetricPct(m.hostCpu))
                    .arg(pcCardDelegate.formatMetricPct(m.hostGpu))
                    .arg(pcCardDelegate.formatMetricMem(m.hostRamBytes))
                    .arg(pcCardDelegate.formatMetricMem(m.hostVramBytes))
            }
        }

        // Display a tooltip with the full name if it's truncated
        ToolTip.text: model.name
        ToolTip.delay: 1000
        ToolTip.timeout: 5000
        ToolTip.visible: (hovered || highlighted) && !liveMetricsHover.containsMouse && pcNameText.truncated

        Loader {
            id: pcContextMenuLoader
            asynchronous: true
            sourceComponent: NavigableMenu {
                id: pcContextMenu
                initiator: pcContextMenuLoader.parent
                MenuItem {
                    text: qsTr("PC Status: %1").arg(model.online ? qsTr("Online") : qsTr("Offline"))
                    font.bold: true
                    enabled: false
                }
                NavigableMenuItem {
                    text: qsTr("Show Stream Window")
                    onTriggered: StreamSessionManager.focusStream(model.uuid)
                    visible: pcCardDelegate.isStreamingLocally && !pcCardDelegate.isStoppingLocally
                }
                NavigableMenuItem {
                    text: qsTr("Disconnect Stream")
                    onTriggered: StreamSessionManager.stopStream(model.uuid)
                    visible: pcCardDelegate.isStreamingLocally && !pcCardDelegate.isStoppingLocally
                }
                NavigableMenuItem {
                    text: qsTr("Force-Close Stream")
                    onTriggered: {
                        disconnectStreamDialog.computerUuid = model.uuid
                        disconnectStreamDialog.computerName = model.name
                        disconnectStreamDialog.forceClose = true
                        disconnectStreamDialog.open()
                    }
                    visible: pcCardDelegate.isStoppingLocally
                }
                NavigableMenuItem {
                    text: qsTr("View All Apps")
                    onTriggered: {
                        var component = Qt.createComponent("AppView.qml")
                        var appView = component.createObject(stackView, {"computerIndex": index, "objectName": model.name, "showHiddenGames": true})
                        stackView.push(appView)
                    }
                    visible: model.online && model.paired
                }
                NavigableMenuItem {
                    text: qsTr("Wake PC")
                    onTriggered: computerModel.wakeComputer(index)
                    visible: !model.online && model.wakeable
                }
                NavigableMenuItem {
                    text: qsTr("Rename PC")
                    onTriggered: {
                        renamePcDialog.pcIndex = index
                        renamePcDialog.originalName = model.name
                        renamePcDialog.open()
                    }
                }
                NavigableMenuItem {
                    text: qsTr("Delete PC")
                    onTriggered: {
                        deletePcDialog.pcIndex = index
                        deletePcDialog.pcName = model.name
                        deletePcDialog.open()
                    }
                }
                NavigableMenuItem {
                    text: qsTr("View Details")
                    onTriggered: {
                        showPcDetailsDialog.pcDetails = model.details
                        showPcDetailsDialog.open()
                    }
                }
                NavigableMenuItem {
                    visible: model.paired && SystemProperties.isDarwin
                    text: model.fileClipboardApproved ? qsTr("Revoke File Clipboard") : qsTr("Approve File Clipboard")
                    onTriggered: {
                        var fingerprint = computerModel.fileClipboardFingerprint(index)
                        if (model.fileClipboardApproved) {
                            computerModel.setFileClipboardApproval(index, fingerprint, false)
                        } else {
                            fileClipboardApprovalDialog.pcIndex = index
                            fileClipboardApprovalDialog.pcName = model.name
                            fileClipboardApprovalDialog.fingerprint = fingerprint
                            fileClipboardApprovalDialog.open()
                        }
                    }
                }
                NavigableMenuItem {
                    visible: model.paired
                    text: qsTr("PC Settings...")
                    onTriggered: {
                        pcSettingsDialog.openForComputer(index, model.name)
                    }
                }
            }
        }

        ToolButton {
            id: pcGearButton
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 16
            z: 2
            width: 32
            height: 32
            padding: 5
            icon.source: "qrc:/res/settings.svg"
            icon.color: pcGearButton.hovered ? window.theme.accent : window.theme.textSecondary
            icon.width: 18
            icon.height: 18
            focusPolicy: Qt.NoFocus
            background: Rectangle {
                radius: 16
                color: pcGearButton.hovered ? window.theme.bgSelected : "transparent"
            }

            onClicked: {
                if (!pcContextMenu) {
                    return
                }
                if (pcContextMenu.popup) {
                    pcContextMenu.popup(pcGearButton, 0, pcGearButton.height)
                }
                else {
                    pcContextMenu.open()
                }
            }

            ToolTip.delay: 600
            ToolTip.timeout: 3000
            ToolTip.visible: hovered
            ToolTip.text: qsTr("%1 options").arg(model.name)
        }

        onClicked: {
            if (pcCardDelegate.isStreamingLocally) {
                StreamSessionManager.focusStream(model.uuid)
                return
            }

            if (model.online) {
                if (!model.serverSupported) {
                    errorDialog.text = qsTr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(model.name)
                    errorDialog.helpText = ""
                    errorDialog.open()
                }
                else if (model.paired) {
                    // go to game view
                    var component = Qt.createComponent("AppView.qml")
                    var appView = component.createObject(stackView, {"computerIndex": index, "objectName": model.name})
                    stackView.push(appView)
                }
                else {
                    var pin = computerModel.generatePinString()

                    // Kick off pairing in the background
                    computerModel.pairComputer(index, pin)

                    // Display the pairing dialog
                    pairDialog.pin = pin
                    pairDialog.open()
                }
            } else if (!model.online) {
                // Using open() here because it may be activated by keyboard
                pcContextMenu.open()
            }
        }

        onPressAndHold: {
            // popup() ensures the menu appears under the mouse cursor
            if (pcContextMenu.popup) {
                pcContextMenu.popup()
            }
            else {
                // Qt 5.9 doesn't have popup()
                pcContextMenu.open()
            }
        }

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.RightButton;
            onClicked: {
                parent.pressAndHold()
            }
        }

        Keys.onMenuPressed: {
            // We must use open() here so the menu is positioned on
            // the ItemDelegate and not where the mouse cursor is
            pcContextMenu.open()
        }

        Keys.onDeletePressed: {
            deletePcDialog.pcIndex = index
            deletePcDialog.pcName = model.name
            deletePcDialog.open()
        }
    }

    ErrorMessageDialog {
        id: errorDialog

        // Using Setup-Guide here instead of Troubleshooting because it's likely that users
        // will arrive here by forgetting to enable GameStream or not forwarding ports.
        helpUrl: "https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide"
    }

    NavigableMessageDialog {
        id: pairDialog
        closePolicy: Popup.CloseOnEscape

        // don't allow edits to the rest of the window while open
        property string pin : "0000"
        text:qsTr("Please enter %1 on your host PC. This dialog will close when pairing is completed.").arg(pin)+"\n\n"+
             qsTr("If your host PC is running Sunshine, navigate to the Sunshine web UI to enter the PIN.")
        standardButtons: Dialog.Cancel
        onRejected: {
            // FIXME: We should interrupt pairing here
        }
    }

    NavigableMessageDialog {
        id: deletePcDialog
        // don't allow edits to the rest of the window while open
        property int pcIndex : -1
        property string pcName : ""
        text: qsTr("Are you sure you want to remove '%1'?").arg(pcName)
        standardButtons: Dialog.Yes | Dialog.No

        onAccepted: {
            computerModel.deleteComputer(pcIndex)
        }
    }

    NavigableMessageDialog {
        id: fileClipboardApprovalDialog
        property int pcIndex: -1
        property string pcName: ""
        property string fingerprint: ""
        text: qsTr("Allow file Copy/Paste with '%1'?").arg(pcName) + "\n\n" +
              qsTr("While streaming with clipboard and file transfer enabled, copying files exchanges metadata first and transfers bytes on demand at Paste. Paste chooses the final folder. This approval applies only to its current pairing certificate. Folders and Cut are unsupported.")
        standardButtons: Dialog.Yes | Dialog.No
        onAccepted: computerModel.setFileClipboardApproval(pcIndex, fingerprint, true)
    }

    NavigableMessageDialog {
        id: disconnectStreamDialog
        property string computerUuid: ""
        property string computerName: ""
        property bool forceClose: false
        text: forceClose
              ? qsTr("Force-close the stream window for '%1'?").arg(computerName)
              : qsTr("Disconnect the active stream to '%1'?").arg(computerName)
        standardButtons: Dialog.Yes | Dialog.No
        onAccepted: StreamSessionManager.stopStream(computerUuid, forceClose)
    }

    function resolveSelectedAdapterId(adapters, selected) {
        var id = selected || ""
        for (var i = 0; i < adapters.length; i++) {
            if (adapters[i].id === id) {
                return id
            }
        }
        return ""
    }

    NavigableDialog {
        id: pcSettingsDialog
        property int pcIndex: -1
        property string pcName: ""
        property string pcFingerprint: ""
        property bool hostOnline: true
        property bool capabilitiesKnown: true
        property bool supportsAdaptiveRefinement: false
        property int adaptiveRefinementTolerance: 4
        property bool supportsHostEncoder: true
        property var availableEncoders: []
        property string overriddenHostEncoderLabel: ""
        property int hostEncoderConfig: StreamingPreferences.HEC_AUTO
        property bool hasMultipleAdapters: false
        property bool hasHostCaptureAdapter: false
        property bool hasHostDisplayBackend: false
        property var displayBackends: []
        property string defaultDisplayBackend: ""
        property string selectedDisplayBackend: ""
        readonly property string effectiveDisplayBackend: selectedDisplayBackend.length > 0
                                                          ? selectedDisplayBackend
                                                          : defaultDisplayBackend
        property var adapters: []
        property string selectedAdapterId: ""
        property string selectedCaptureAdapterId: ""
        property int videoModeOverride: -1
        property int hostResolutionModeOverride: -1
        property int muteHostSpeakersOverride: -1
        property int gameOptimizationsOverride: -1
        property int quitAppAfterOverride: -1
        property int videoDecoderOverride: -1
        property int videoCodecOverride: -1
        property int rendererOverride: -1
        property int losslessDecoderOverride: -1
        property string detectedHostOs: "unknown"
        property string hostOsOverride: ""
        property int shortcutTranslationOverride: -1
        property bool supportsLosslessVideo: false
        property int openGeneration: 0

        readonly property int globalVideoMode: (StreamingPreferences.enableLosslessMode ||
                                                StreamingPreferences.enableHdr ||
                                                StreamingPreferences.enableYUV444 || true)
                                               ? StreamingPreferences.videoMode()
                                               : StreamingPreferences.VM_STANDARD

        readonly property int globalHostResolutionMode: (StreamingPreferences.matchHostResolution ||
                                                         StreamingPreferences.revertHostResolution || true)
                                                        ? StreamingPreferences.hostResolutionMode()
                                                        : StreamingPreferences.HRM_OFF

        readonly property int effectiveVideoMode: videoModeOverride < 0
                                                  ? globalVideoMode
                                                  : videoModeOverride

        readonly property bool effectiveLosslessMode: effectiveVideoMode === StreamingPreferences.VM_LOSSLESS
        readonly property bool effectiveAdaptiveRefinement: effectiveVideoMode === StreamingPreferences.VM_ADAPTIVE_REFINEMENT
        readonly property bool effectiveHdr: effectiveVideoMode === StreamingPreferences.VM_HDR ||
                                             effectiveVideoMode === StreamingPreferences.VM_HDR_YUV444
        readonly property bool effectiveYuv444: effectiveVideoMode === StreamingPreferences.VM_YUV444 ||
                                                effectiveVideoMode === StreamingPreferences.VM_HDR_YUV444

        readonly property int rawVideoDecoder: videoDecoderOverride < 0
                                               ? StreamingPreferences.videoDecoderSelection
                                               : videoDecoderOverride

        readonly property int rawVideoCodec: videoCodecOverride < 0
                                             ? StreamingPreferences.videoCodecConfig
                                             : videoCodecOverride

        readonly property int rawRenderer: rendererOverride < 0
                                           ? StreamingPreferences.rendererSelection
                                           : rendererOverride

        readonly property int postAdaptiveRenderer: (!effectiveLosslessMode &&
                                                     effectiveAdaptiveRefinement &&
                                                     SystemProperties.isDarwin &&
                                                     (rawRenderer === StreamingPreferences.RS_VULKAN ||
                                                      rawRenderer === StreamingPreferences.RS_AVSBDL))
                                                    ? StreamingPreferences.RS_METAL
                                                    : rawRenderer

        readonly property bool swAvsbdlConflict: !effectiveLosslessMode &&
                                                 SystemProperties.isDarwin &&
                                                 rawVideoDecoder === StreamingPreferences.VDS_FORCE_SOFTWARE &&
                                                 postAdaptiveRenderer === StreamingPreferences.RS_AVSBDL

        readonly property bool avsbdlOverrideWinsOverInheritedSw: swAvsbdlConflict &&
                                                                  rendererOverride === StreamingPreferences.RS_AVSBDL &&
                                                                  videoDecoderOverride !== StreamingPreferences.VDS_FORCE_SOFTWARE

        readonly property int effectiveVideoDecoder: avsbdlOverrideWinsOverInheritedSw
                                                     ? StreamingPreferences.VDS_AUTO
                                                     : rawVideoDecoder

        readonly property int effectiveVideoCodec: (!effectiveLosslessMode &&
                                                    effectiveHdr &&
                                                    rawVideoCodec === StreamingPreferences.VCC_FORCE_H264)
                                                   ? StreamingPreferences.VCC_AUTO
                                                   : rawVideoCodec

        readonly property int effectiveRenderer: (swAvsbdlConflict && !avsbdlOverrideWinsOverInheritedSw)
                                                 ? StreamingPreferences.RS_AUTO
                                                 : postAdaptiveRenderer

        readonly property int effectiveHostResolutionMode: hostResolutionModeOverride < 0
                                                           ? globalHostResolutionMode
                                                           : hostResolutionModeOverride

        readonly property bool adaptiveRefinementWillActivate: effectiveAdaptiveRefinement &&
                                                               SystemProperties.isDarwin &&
                                                               (!capabilitiesKnown || supportsAdaptiveRefinement)

        onEffectiveHdrChanged: normalizeExclusiveOverrides()
        onEffectiveAdaptiveRefinementChanged: normalizeExclusiveOverrides()

        width: Overlay.overlay ? Math.min(680, Math.max(360, Overlay.overlay.width - 40)) : 680
        standardButtons: Dialog.Ok | Dialog.Cancel

        onOpened: {
            SdlGamepadKeyNavigation.setUiNavMode(true)
            pcVideoModeComboBox.forceActiveFocus()
        }

        onClosed: {
            SdlGamepadKeyNavigation.setUiNavMode(false)
            adaptiveInfoHoverTimer.stop()
            adaptiveInfoButton.pinned = false
            adaptiveInfoToolTip.close()
            stackView.forceActiveFocus()
        }

        function openForComputer(index, name) {
            var cfg = computerModel.getPcSettings(index)
            pcIndex = index
            pcName = name
            pcFingerprint = cfg.fingerprint || ""
            hostOnline = !!cfg.hostOnline
            capabilitiesKnown = cfg.capabilitiesKnown === undefined ? true : !!cfg.capabilitiesKnown
            supportsAdaptiveRefinement = !!cfg.supportsAdaptiveTileRefinement
            adaptiveRefinementTolerance = cfg.adaptiveTileRefinementTolerance !== undefined ? cfg.adaptiveTileRefinementTolerance : 4
            adaptiveToleranceSlider.value = adaptiveRefinementTolerance
            supportsHostEncoder = cfg.supportsHostEncoder === undefined ? true : !!cfg.supportsHostEncoder
            availableEncoders = cfg.availableEncoders || []
            var rawHostEnc = cfg.hostEncoderConfig !== undefined ? cfg.hostEncoderConfig : StreamingPreferences.HEC_AUTO
            if (capabilitiesKnown && availableEncoders.length > 0 && !isHostEncoderSupported(rawHostEnc)) {
                overriddenHostEncoderLabel = hostEncoderShortName(rawHostEnc)
                hostEncoderConfig = StreamingPreferences.HEC_AUTO
            } else {
                overriddenHostEncoderLabel = ""
                hostEncoderConfig = rawHostEnc
            }
            hasMultipleAdapters = !!cfg.hasMultipleAdapters
            hasHostCaptureAdapter = !!cfg.hasHostCaptureAdapter
            hasHostDisplayBackend = !!cfg.hasHostDisplayBackend
            displayBackends = cfg.displayBackends || []
            defaultDisplayBackend = cfg.defaultDisplayBackend || ""
            selectedDisplayBackend = cfg.selectedDisplayBackend || ""

            var nextAdapters = cfg.adapters || []
            selectedAdapterId = resolveSelectedAdapterId(nextAdapters, cfg.selectedAdapterId)
            selectedCaptureAdapterId = resolveSelectedAdapterId(nextAdapters, cfg.selectedCaptureAdapterId)
            adapters = nextAdapters

            supportsLosslessVideo = !!cfg.supportsLosslessVideo
            videoModeOverride = cfg.videoModeOverride !== undefined ? cfg.videoModeOverride : -1
            hostResolutionModeOverride = cfg.hostResolutionModeOverride !== undefined ? cfg.hostResolutionModeOverride : -1
            muteHostSpeakersOverride = cfg.muteHostSpeakersOverride !== undefined ? cfg.muteHostSpeakersOverride : -1
            gameOptimizationsOverride = cfg.gameOptimizationsOverride !== undefined ? cfg.gameOptimizationsOverride : -1
            quitAppAfterOverride = cfg.quitAppAfterOverride !== undefined ? cfg.quitAppAfterOverride : -1
            videoDecoderOverride = cfg.videoDecoderOverride !== undefined ? cfg.videoDecoderOverride : -1
            videoCodecOverride = cfg.videoCodecOverride !== undefined ? cfg.videoCodecOverride : -1
            rendererOverride = cfg.rendererOverride !== undefined ? cfg.rendererOverride : -1
            losslessDecoderOverride = cfg.losslessDecoderOverride !== undefined ? cfg.losslessDecoderOverride : -1
            detectedHostOs = cfg.detectedHostOs || "unknown"
            hostOsOverride = cfg.hostOsOverride || ""
            shortcutTranslationOverride = cfg.shortcutTranslationOverride !== undefined ? cfg.shortcutTranslationOverride : -1

            normalizeExclusiveOverrides()

            pcSettingsFlickable.contentY = 0
            openGeneration += 1
            pcHostEncoderComboBox.rebuildAndSync()
            syncAdapterCombos()
            syncDisplayBackendCombo()
            open()
        }

        function isHostEncoderSupported(hec) {
            if (hec === StreamingPreferences.HEC_AUTO || !capabilitiesKnown || !availableEncoders || availableEncoders.length === 0) {
                return true
            }
            if (hec === StreamingPreferences.HEC_HARDWARE_VAAPI) {
                return availableEncoders.indexOf("vaapi") >= 0
            }
            if (hec === StreamingPreferences.HEC_HARDWARE_VULKAN) {
                return availableEncoders.indexOf("vulkan") >= 0
            }
            if (hec === StreamingPreferences.HEC_SOFTWARE) {
                return availableEncoders.indexOf("software") >= 0
            }
            return true
        }

        function hostEncoderShortName(hec) {
            switch (hec) {
            case StreamingPreferences.HEC_HARDWARE_VAAPI: return "VAAPI"
            case StreamingPreferences.HEC_HARDWARE_VULKAN: return "Vulkan"
            case StreamingPreferences.HEC_SOFTWARE: return qsTr("Software (CPU)")
            default: return qsTr("Automatic")
            }
        }

        function normalizeExclusiveOverrides() {
            if (effectiveHdr && videoCodecOverride === StreamingPreferences.VCC_FORCE_H264) {
                videoCodecOverride = (StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_H264)
                                     ? StreamingPreferences.VCC_AUTO
                                     : -1
            }
            if (effectiveAdaptiveRefinement && SystemProperties.isDarwin) {
                if (hostResolutionModeOverride === StreamingPreferences.HRM_OFF) {
                    hostResolutionModeOverride = -1
                }
                if (rendererOverride === StreamingPreferences.RS_VULKAN ||
                    rendererOverride === StreamingPreferences.RS_AVSBDL) {
                    rendererOverride = -1
                }
            }
            if (SystemProperties.isDarwin &&
                videoDecoderOverride === StreamingPreferences.VDS_FORCE_SOFTWARE &&
                rendererOverride === StreamingPreferences.RS_AVSBDL) {
                rendererOverride = -1
            }
        }

        function syncAdapterCombos() {
            pcAdapterListModel.clear()
            pcAdapterListModel.append({ "text": qsTr("Automatic (Host default)"), "adapterId": "" })
            var encIdx = 0
            for (var i = 0; i < adapters.length; i++) {
                var a = adapters[i]
                var label = a.isDefault ? qsTr("%1 (Host Default)").arg(a.name) : a.name
                pcAdapterListModel.append({ "text": label, "adapterId": a.id })
                if (a.id === selectedAdapterId) {
                    encIdx = i + 1
                }
            }
            pcAdapterComboBox.currentIndex = encIdx
            pcAdapterComboBox.recalculateWidth()

            var isX11Backend = (effectiveDisplayBackend === "x11")
            pcCaptureAdapterListModel.clear()
            pcCaptureAdapterListModel.append({
                "text": isX11Backend ? qsTr("Automatic (Host current X11)") : qsTr("Automatic (Host active display)"),
                "adapterId": ""
            })
            var capIdx = 0
            for (var j = 0; j < adapters.length; j++) {
                var ca = adapters[j]
                var capLabel = ca.isCaptureDefault
                        ? (isX11Backend ? qsTr("%1 (Active X11)").arg(ca.name) : qsTr("%1 (Active Display)").arg(ca.name))
                        : ca.name
                pcCaptureAdapterListModel.append({ "text": capLabel, "adapterId": ca.id })
                if (ca.id === selectedCaptureAdapterId) {
                    capIdx = j + 1
                }
            }
            pcCaptureAdapterComboBox.currentIndex = capIdx
            pcCaptureAdapterComboBox.recalculateWidth()
        }

        function syncDisplayBackendCombo() {
            pcDisplayBackendListModel.clear()
            var defLabel = qsTr("Default")
            if (defaultDisplayBackend === "wayland") {
                defLabel = qsTr("Default (Wayland)")
            } else if (defaultDisplayBackend === "x11") {
                defLabel = qsTr("Default (X11)")
            }
            pcDisplayBackendListModel.append({ "text": defLabel, "backendId": "" })
            var idx = 0
            for (var i = 0; i < displayBackends.length; i++) {
                var b = displayBackends[i]
                var label = (b === "wayland") ? "Wayland" : (b === "x11" ? "X11" : b)
                pcDisplayBackendListModel.append({ "text": label, "backendId": b })
                if (b === selectedDisplayBackend) {
                    idx = i + 1
                }
            }
            pcDisplayBackendComboBox.currentIndex = idx
            pcDisplayBackendComboBox.recalculateWidth()
        }

        function enumGlobalLabel(key) {
            switch (key) {
            case "videoDecoder":
                switch (StreamingPreferences.videoDecoderSelection) {
                case StreamingPreferences.VDS_FORCE_SOFTWARE: return qsTr("Software")
                case StreamingPreferences.VDS_FORCE_HARDWARE: return qsTr("Hardware")
                default: return qsTr("Automatic")
                }
            case "videoCodec":
                switch (StreamingPreferences.videoCodecConfig) {
                case StreamingPreferences.VCC_FORCE_H264: return "H.264"
                case StreamingPreferences.VCC_FORCE_HEVC: return "HEVC"
                case StreamingPreferences.VCC_FORCE_AV1: return "AV1"
                default: return qsTr("Automatic")
                }
            case "renderer":
                switch (StreamingPreferences.rendererSelection) {
                case StreamingPreferences.RS_VULKAN: return "Vulkan"
                case StreamingPreferences.RS_METAL: return "Metal"
                case StreamingPreferences.RS_AVSBDL: return "AVSampleBufferDisplayLayer"
                default: return qsTr("Automatic")
                }
            case "losslessDecoder":
                switch (StreamingPreferences.losslessDecoderMode) {
                case StreamingPreferences.LDM_GPU: return qsTr("GPU Compute")
                case StreamingPreferences.LDM_CPU: return qsTr("CPU SIMD")
                default: return qsTr("Automatic")
                }
            default:
                return ""
            }
        }

        function enumValue(key) {
            switch (key) {
            case "videoDecoder": return videoDecoderOverride
            case "videoCodec": return videoCodecOverride
            case "renderer": return rendererOverride
            case "losslessDecoder": return losslessDecoderOverride
            default: return -1
            }
        }

        function setEnumValue(key, val) {
            switch (key) {
            case "videoDecoder":
                videoDecoderOverride = val
                if (SystemProperties.isDarwin &&
                    val === StreamingPreferences.VDS_FORCE_SOFTWARE &&
                    rendererOverride === StreamingPreferences.RS_AVSBDL) {
                    rendererOverride = -1
                }
                break
            case "videoCodec":
                videoCodecOverride = val
                break
            case "renderer":
                rendererOverride = val
                if (SystemProperties.isDarwin &&
                    val === StreamingPreferences.RS_AVSBDL &&
                    videoDecoderOverride === StreamingPreferences.VDS_FORCE_SOFTWARE) {
                    videoDecoderOverride = -1
                }
                break
            case "losslessDecoder":
                losslessDecoderOverride = val
                break
            }
        }

        function enumChoices(key, hdrActive, adaptiveActive, effDec, effRen, openGen) {
            void(openGen)
            var isDarwin = SystemProperties.isDarwin
            var avsbdlBlocksSw = isDarwin && !adaptiveActive && effRen === StreamingPreferences.RS_AVSBDL
            var swBlocksAvsbdl = isDarwin && effDec === StreamingPreferences.VDS_FORCE_SOFTWARE
            var adaptiveBlocksNonMetal = isDarwin && adaptiveActive

            var list = [{
                text: qsTr("Global Default (%1)").arg(enumGlobalLabel(key)),
                val: -1,
                itemEnabled: true
            }]
            switch (key) {
            case "videoDecoder":
                list.push({ text: qsTr("Automatic"), val: StreamingPreferences.VDS_AUTO, itemEnabled: true })
                list.push({
                    text: avsbdlBlocksSw
                          ? qsTr("Force software decoding (Unavailable with AVSampleBufferDisplayLayer)")
                          : qsTr("Force software decoding"),
                    val: StreamingPreferences.VDS_FORCE_SOFTWARE,
                    itemEnabled: !avsbdlBlocksSw
                })
                list.push({ text: qsTr("Force hardware decoding"), val: StreamingPreferences.VDS_FORCE_HARDWARE, itemEnabled: true })
                break
            case "videoCodec":
                list.push({ text: qsTr("Automatic"), val: StreamingPreferences.VCC_AUTO, itemEnabled: true })
                list.push({
                    text: hdrActive ? qsTr("H.264 (Unavailable with 10-bit HDR)") : "H.264",
                    val: StreamingPreferences.VCC_FORCE_H264,
                    itemEnabled: !hdrActive
                })
                list.push({ text: "HEVC (H.265)", val: StreamingPreferences.VCC_FORCE_HEVC, itemEnabled: true })
                list.push({ text: "AV1", val: StreamingPreferences.VCC_FORCE_AV1, itemEnabled: true })
                break
            case "renderer":
                list.push({ text: qsTr("Automatic"), val: StreamingPreferences.RS_AUTO, itemEnabled: true })
                list.push({
                    text: "Vulkan",
                    val: StreamingPreferences.RS_VULKAN,
                    itemEnabled: !adaptiveBlocksNonMetal
                })
                list.push({ text: "Metal", val: StreamingPreferences.RS_METAL, itemEnabled: true })
                list.push({
                    text: (!adaptiveBlocksNonMetal && swBlocksAvsbdl)
                          ? qsTr("AVSampleBufferDisplayLayer (Requires hardware decoding)")
                          : "AVSampleBufferDisplayLayer",
                    val: StreamingPreferences.RS_AVSBDL,
                    itemEnabled: !adaptiveBlocksNonMetal && !swBlocksAvsbdl
                })
                break
            case "losslessDecoder":
                list.push({ text: qsTr("Automatic (GPU Compute / CPU)"), val: StreamingPreferences.LDM_AUTO, itemEnabled: true })
                list.push({ text: qsTr("GPU Compute (Metal / D3D11 / Vulkan)"), val: StreamingPreferences.LDM_GPU, itemEnabled: true })
                list.push({ text: qsTr("CPU SIMD (Software + SDL/Native)"), val: StreamingPreferences.LDM_CPU, itemEnabled: true })
                break
            }
            return list
        }

        function enumOverrideNote(key, hdrActive, adaptiveActive, effDec, effRen, losslessActive, decOv, codecOv, renOv) {
            if (losslessActive) {
                return ""
            }
            var isDarwin = SystemProperties.isDarwin
            if (key === "videoDecoder") {
                if (isDarwin && !adaptiveActive && effRen === StreamingPreferences.RS_AVSBDL) {
                    if (decOv < 0 && StreamingPreferences.videoDecoderSelection === StreamingPreferences.VDS_FORCE_SOFTWARE) {
                        return qsTr("Overridden to Automatic because AVSampleBufferDisplayLayer requires hardware VideoToolbox decoding.")
                    }
                    return qsTr("Force software decoding is disabled because AVSampleBufferDisplayLayer requires hardware VideoToolbox decoding.")
                }
                return ""
            }
            if (key === "videoCodec") {
                if (hdrActive) {
                    if (codecOv < 0 && StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_H264) {
                        return qsTr("Overridden to Automatic while 10-bit HDR is active (H.264 only supports 8-bit SDR).")
                    }
                    return qsTr("H.264 is disabled while 10-bit HDR is active because H.264 only supports 8-bit SDR.")
                }
                return ""
            }
            if (key === "renderer" && isDarwin) {
                if (adaptiveActive) {
                    if (renOv < 0 &&
                        (StreamingPreferences.rendererSelection === StreamingPreferences.RS_VULKAN ||
                         StreamingPreferences.rendererSelection === StreamingPreferences.RS_AVSBDL)) {
                        return qsTr("Overridden to Metal while Adaptive Lossless Text is active.")
                    }
                    return qsTr("Vulkan and AVSampleBufferDisplayLayer are disabled while Adaptive Lossless Text is active (requires Metal).")
                }
                if (effDec === StreamingPreferences.VDS_FORCE_SOFTWARE) {
                    if (renOv < 0 && StreamingPreferences.rendererSelection === StreamingPreferences.RS_AVSBDL) {
                        return qsTr("Overridden to Automatic while Force software decoding is active (AVSampleBufferDisplayLayer requires hardware VideoToolbox decoding).")
                    }
                    return qsTr("AVSampleBufferDisplayLayer is disabled while Force software decoding is active because it requires hardware VideoToolbox decoding.")
                }
            }
            return ""
        }

        function videoModeShortLabel(mode) {
            switch (mode) {
            case StreamingPreferences.VM_YUV444: return qsTr("YUV 4:4:4")
            case StreamingPreferences.VM_ADAPTIVE_REFINEMENT: return qsTr("Adaptive Lossless Text")
            case StreamingPreferences.VM_HDR: return qsTr("HDR")
            case StreamingPreferences.VM_HDR_YUV444: return qsTr("HDR + YUV 4:4:4")
            case StreamingPreferences.VM_LOSSLESS: return qsTr("Bit-Exact Lossless")
            case StreamingPreferences.VM_STANDARD:
            default:
                return qsTr("Standard (4:2:0)")
            }
        }

        function hostResolutionShortLabel(mode) {
            switch (mode) {
            case StreamingPreferences.HRM_MATCH_KEEP: return qsTr("Match (Keep)")
            case StreamingPreferences.HRM_MATCH_REVERT: return qsTr("Match & Revert")
            case StreamingPreferences.HRM_OFF:
            default:
                return qsTr("Off")
            }
        }

        function shortcutTranslationShortLabel(mode) {
            switch (mode) {
            case StreamingPreferences.STM_AUTO: return qsTr("Idiomatic")
            case StreamingPreferences.STM_SWAP_CMD_CTRL: return qsTr("Swap Cmd/Ctrl")
            case StreamingPreferences.STM_OFF:
            default:
                return qsTr("Off")
            }
        }

        function hostOsShortLabel(osStr) {
            switch (osStr) {
            case "linux": return "Linux"
            case "windows": return "Windows"
            case "macos": return "macOS"
            default: return qsTr("Unknown")
            }
        }

        function overrideGlobalDefault(key) {
            switch (key) {
            case "muteHostSpeakers": return !StreamingPreferences.playAudioOnHost
            case "gameOptimizations": return StreamingPreferences.gameOptimizations
            case "quitAppAfter": return StreamingPreferences.quitAppAfter
            default: return false
            }
        }

        function overrideValue(key) {
            switch (key) {
            case "muteHostSpeakers": return muteHostSpeakersOverride
            case "gameOptimizations": return gameOptimizationsOverride
            case "quitAppAfter": return quitAppAfterOverride
            default: return -1
            }
        }

        function setOverrideValue(key, state) {
            switch (key) {
            case "muteHostSpeakers":
                muteHostSpeakersOverride = state
                break
            case "gameOptimizations":
                gameOptimizationsOverride = state
                break
            case "quitAppAfter":
                quitAppAfterOverride = state
                break
            }
        }

        function overrideToolTip(key) {
            switch (key) {
            case "muteHostSpeakers":
                return qsTr("You must restart any game currently in progress for this setting to take effect.")
            case "gameOptimizations":
                return qsTr("Lets the host apply optimized game or session display settings for streaming.")
            case "quitAppAfter":
                return qsTr("This will close the app or game you are streaming when you end your stream. You will lose any unsaved progress!")
            default:
                return ""
            }
        }

        onAccepted: {
            if (pcIndex >= 0 && pcFingerprint.length > 0) {
                var payload = {
                    "videoModeOverride": videoModeOverride,
                    "hostResolutionModeOverride": hostResolutionModeOverride,
                    "adaptiveTileRefinementTolerance": adaptiveRefinementTolerance,
                    "hostEncoderConfig": hostEncoderConfig,
                    "muteHostSpeakersOverride": muteHostSpeakersOverride,
                    "gameOptimizationsOverride": gameOptimizationsOverride,
                    "quitAppAfterOverride": quitAppAfterOverride,
                    "videoDecoderOverride": videoDecoderOverride,
                    "videoCodecOverride": videoCodecOverride,
                    "rendererOverride": rendererOverride,
                    "losslessDecoderOverride": losslessDecoderOverride,
                    "hostOsOverride": hostOsOverride,
                    "shortcutTranslationOverride": shortcutTranslationOverride
                }
                if (hasMultipleAdapters) {
                    payload["selectedAdapterId"] = selectedAdapterId
                    if (hasHostCaptureAdapter) {
                        payload["selectedCaptureAdapterId"] = selectedCaptureAdapterId
                    }
                }
                if (hasHostDisplayBackend && displayBackends.length > 1) {
                    payload["selectedDisplayBackend"] = selectedDisplayBackend
                }
                computerModel.setPcSettings(pcIndex, pcFingerprint, payload)
            }
        }

        ColumnLayout {
            width: pcSettingsDialog.availableWidth
            spacing: 10

            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: qsTr("%1 Settings").arg(pcSettingsDialog.pcName)
                font.bold: true
                font.pointSize: 14
            }

            Flickable {
                id: pcSettingsFlickable
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(pcSettingsColumn.implicitHeight, Overlay.overlay ? Math.max(240, Overlay.overlay.height - 170) : 420)
                contentWidth: width
                contentHeight: pcSettingsColumn.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar {
                    policy: pcSettingsFlickable.contentHeight > pcSettingsFlickable.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
                }

                ColumnLayout {
                    id: pcSettingsColumn
                    width: parent.width - 12
                    spacing: 10

                    Label {
                        Layout.fillWidth: true
                        text: qsTr("Video & Host Encoder")
                        font.bold: true
                        color: window.theme.accent
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6

                            Label {
                                text: qsTr("Video mode")
                                wrapMode: Text.Wrap
                            }

                            Rectangle {
                                id: adaptiveInfoButton
                                width: 18
                                height: 18
                                radius: 9
                                color: adaptiveInfoHover.containsMouse || pinned ? window.theme.accentHoverBg : "transparent"
                                border.width: 1
                                border.color: adaptiveInfoHover.containsMouse || pinned ? window.theme.accent : window.theme.textSecondary

                                property bool pinned: false

                                Label {
                                    anchors.centerIn: parent
                                    text: "i"
                                    color: adaptiveInfoHover.containsMouse || adaptiveInfoButton.pinned ? window.theme.accent : window.theme.textSecondary
                                    font.bold: true
                                    font.pointSize: 9
                                }

                                Timer {
                                    id: adaptiveInfoHoverTimer
                                    interval: 150
                                    onTriggered: {
                                        if (adaptiveInfoHover.containsMouse && !adaptiveInfoToolTip.opened) {
                                            adaptiveInfoToolTip.open()
                                        }
                                    }
                                }

                                MouseArea {
                                    id: adaptiveInfoHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onEntered: {
                                        if (!adaptiveInfoButton.pinned) {
                                            adaptiveInfoHoverTimer.restart()
                                        }
                                    }
                                    onExited: {
                                        adaptiveInfoHoverTimer.stop()
                                        if (!adaptiveInfoButton.pinned) {
                                            adaptiveInfoToolTip.close()
                                        }
                                    }
                                    onClicked: {
                                        adaptiveInfoHoverTimer.stop()
                                        if (adaptiveInfoButton.pinned) {
                                            adaptiveInfoButton.pinned = false
                                            adaptiveInfoToolTip.close()
                                        } else {
                                            adaptiveInfoButton.pinned = true
                                            adaptiveInfoToolTip.open()
                                        }
                                    }
                                }

                                Text {
                                    id: adaptiveInfoTextHelper
                                    visible: false
                                    font: adaptiveInfoToolTip.font
                                    textFormat: Text.PlainText
                                    text: adaptiveInfoToolTip.text
                                }

                                StyledToolTip {
                                    id: adaptiveInfoToolTip
                                    parent: adaptiveInfoButton
                                    timeout: -1
                                    closePolicy: adaptiveInfoButton.pinned
                                                 ? (Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent)
                                                 : Popup.NoAutoClose
                                    contentWidth: Math.min(adaptiveInfoTextHelper.width, 380)
                                    text: qsTr("Video modes are mutually exclusive per session:\n• Standard (4:2:0): fastest for games/video.\n• YUV 4:4:4: full chroma for sharp text.\n• Adaptive Lossless Text (macOS): fast 4:2:0 motion + lossless RGB over paired mTLS ONLY for settled 64x64 text/UI tiles.\n• Bit-Exact Lossless: pixel-exact RGB24 over LAN.")
                                    onClosed: adaptiveInfoButton.pinned = false
                                }
                            }

                            Item {
                                Layout.fillWidth: true
                            }
                        }

                        AutoResizingComboBox {
                            id: pcVideoModeComboBox
                            maximumWidth: 400
                            textRole: "text"
                            enabledRole: "itemEnabled"
                            readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                            readonly property int currentOverrideVal: pcSettingsDialog.videoModeOverride

                            function buildModel() {
                                var hdrOk = SystemProperties.supportsHdr
                                var adaptiveOk = SystemProperties.isDarwin && (!pcSettingsDialog.capabilitiesKnown || pcSettingsDialog.supportsAdaptiveRefinement)
                                var losslessOk = !pcSettingsDialog.capabilitiesKnown || pcSettingsDialog.supportsLosslessVideo
                                var saved = pcSettingsDialog.videoModeOverride
                                return [
                                    {
                                        text: qsTr("Global Default (%1)").arg(pcSettingsDialog.videoModeShortLabel(pcSettingsDialog.globalVideoMode)),
                                        val: -1,
                                        itemEnabled: true
                                    },
                                    {
                                        text: qsTr("Standard (YUV 4:2:0 SDR)"),
                                        val: StreamingPreferences.VM_STANDARD,
                                        itemEnabled: true
                                    },
                                    {
                                        text: qsTr("YUV 4:4:4 (Sharp Text / Desktop)"),
                                        val: StreamingPreferences.VM_YUV444,
                                        itemEnabled: true
                                    },
                                    {
                                        text: adaptiveOk
                                              ? qsTr("Adaptive Lossless Text (4:2:0 + RGB Tiles)")
                                              : (!SystemProperties.isDarwin
                                                 ? qsTr("Adaptive Lossless Text (macOS Metal only)")
                                                 : qsTr("Adaptive Lossless Text (Unsupported by host)")),
                                        val: StreamingPreferences.VM_ADAPTIVE_REFINEMENT,
                                        itemEnabled: adaptiveOk || saved === StreamingPreferences.VM_ADAPTIVE_REFINEMENT
                                    },
                                    {
                                        text: hdrOk ? qsTr("HDR (10-bit)") : qsTr("HDR (10-bit — Unsupported on client)"),
                                        val: StreamingPreferences.VM_HDR,
                                        itemEnabled: hdrOk || saved === StreamingPreferences.VM_HDR
                                    },
                                    {
                                        text: hdrOk ? qsTr("HDR + YUV 4:4:4 (10-bit Native)") : qsTr("HDR + YUV 4:4:4 (Unsupported on client)"),
                                        val: StreamingPreferences.VM_HDR_YUV444,
                                        itemEnabled: hdrOk || saved === StreamingPreferences.VM_HDR_YUV444
                                    },
                                    {
                                        text: losslessOk ? qsTr("Bit-Exact Lossless (RGB24 — SDLL v1)") : qsTr("Bit-Exact Lossless (Unsupported by host)"),
                                        val: StreamingPreferences.VM_LOSSLESS,
                                        itemEnabled: losslessOk || saved === StreamingPreferences.VM_LOSSLESS
                                    }
                                ]
                            }

                            function syncIndex() {
                                var targetVal = pcSettingsDialog.videoModeOverride
                                var idx = 0
                                for (var i = 0; i < model.length; i++) {
                                    if (model[i].val === targetVal) {
                                        idx = i
                                        break
                                    }
                                }
                                currentIndex = idx
                                recalculateWidth()
                            }

                            model: buildModel()
                            Component.onCompleted: syncIndex()
                            onDialogOpenGenChanged: {
                                model = buildModel()
                                syncIndex()
                            }
                            onCurrentOverrideValChanged: {
                                model = buildModel()
                                syncIndex()
                            }
                            onActivated: function(idx) {
                                var targetIdx = (idx !== undefined) ? idx : currentIndex
                                if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                    return
                                }
                                if (currentIndex >= 0 && currentIndex < model.length) {
                                    pcSettingsDialog.videoModeOverride = model[currentIndex].val
                                }
                            }
                        }
                    }

                    InlineNoticeBanner {
                        id: pcVideoModeBanner
                        Layout.fillWidth: true

                        readonly property int mode: pcSettingsDialog.effectiveVideoMode
                        readonly property bool nonPacked444Renderer: (SystemProperties.isDarwin &&
                                                                        pcSettingsDialog.effectiveRenderer !== StreamingPreferences.RS_AUTO &&
                                                                        pcSettingsDialog.effectiveRenderer !== StreamingPreferences.RS_METAL) ||
                                                                       (SystemProperties.clientOs === "linux" &&
                                                                        pcSettingsDialog.effectiveRenderer !== StreamingPreferences.RS_AUTO &&
                                                                        pcSettingsDialog.effectiveRenderer !== StreamingPreferences.RS_VULKAN) ||
                                                                       (SystemProperties.clientOs === "windows" &&
                                                                        pcSettingsDialog.effectiveRenderer !== StreamingPreferences.RS_AUTO)
                        readonly property bool hostMissingLossless: mode === StreamingPreferences.VM_LOSSLESS &&
                                                                    pcSettingsDialog.capabilitiesKnown &&
                                                                    !pcSettingsDialog.supportsLosslessVideo
                        readonly property bool adaptiveNotDarwin: mode === StreamingPreferences.VM_ADAPTIVE_REFINEMENT && !SystemProperties.isDarwin
                        readonly property bool hostMissingAdaptive: mode === StreamingPreferences.VM_ADAPTIVE_REFINEMENT &&
                                                                    SystemProperties.isDarwin &&
                                                                    pcSettingsDialog.capabilitiesKnown &&
                                                                    !pcSettingsDialog.supportsAdaptiveRefinement
                        readonly property bool clientMissingHdr: pcSettingsDialog.effectiveHdr && !SystemProperties.supportsHdr
                        readonly property bool yuv444CodecConflict: mode === StreamingPreferences.VM_YUV444 &&
                                                                    (pcSettingsDialog.effectiveVideoCodec === StreamingPreferences.VCC_FORCE_H264 ||
                                                                     pcSettingsDialog.effectiveVideoCodec === StreamingPreferences.VCC_FORCE_AV1)
                        readonly property bool yuv444RendererConflict: mode === StreamingPreferences.VM_YUV444 && nonPacked444Renderer
                        readonly property bool hasWarning: hostMissingLossless || adaptiveNotDarwin || hostMissingAdaptive ||
                                                         clientMissingHdr || yuv444CodecConflict || yuv444RendererConflict

                        severity: hasWarning
                                  ? "warning"
                                  : (mode === StreamingPreferences.VM_STANDARD ? "muted" : "info")
                        text: {
                            if (hostMissingLossless) {
                                return qsTr("Conflict: Bit-exact lossless mode is selected (or inherited from Global), but this host does not advertise lossless_video.")
                            }
                            if (mode === StreamingPreferences.VM_LOSSLESS) {
                                return qsTr("Bit-exact RGB24 streaming over LAN. Bypasses lossy video decoder, codec, renderer, and host encoder settings for this PC.")
                            }
                            if (adaptiveNotDarwin) {
                                return qsTr("Conflict: Adaptive Lossless Text requires the macOS Metal renderer.")
                            }
                            if (hostMissingAdaptive) {
                                return qsTr("Conflict: This host does not currently advertise adaptive_tile_refinement.")
                            }
                            if (mode === StreamingPreferences.VM_ADAPTIVE_REFINEMENT) {
                                if (!pcSettingsDialog.capabilitiesKnown) {
                                    return qsTr("Host is offline; adaptive_tile_refinement support will be verified on connect.")
                                }
                                return qsTr("Active: Streams native 4:2:0 with mTLS lossless QOI-RGB24 refinement on settled 64x64 text/UI tiles.")
                            }
                            if (clientMissingHdr) {
                                return qsTr("Conflict: HDR is not supported on this client display.")
                            }
                            if (mode === StreamingPreferences.VM_HDR_YUV444) {
                                return qsTr("10-bit HDR + YUV 4:4:4 requires a host with native 10-bit 4:4:4 support.")
                            }
                            if (mode === StreamingPreferences.VM_HDR) {
                                return qsTr("10-bit HDR streaming active for this PC.")
                            }
                            if (yuv444CodecConflict || yuv444RendererConflict) {
                                var yuv444Warnings = []
                                if (yuv444CodecConflict) {
                                    yuv444Warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or HEVC codec; H.264/AV1 falls back to 4:2:0 on hosts without native 4:4:4."))
                                }
                                if (yuv444RendererConflict) {
                                    if (SystemProperties.isDarwin) {
                                        yuv444Warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or Metal renderer on macOS; Vulkan/AVSampleBufferDisplayLayer falls back to 4:2:0."))
                                    } else if (SystemProperties.clientOs === "linux") {
                                        yuv444Warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic or Vulkan renderer on Linux; other renderers fall back to 4:2:0."))
                                    } else {
                                        yuv444Warnings.push(qsTr("Packed hardware 4:4:4 requires Automatic renderer (D3D11VA) on Windows; other renderers fall back to 4:2:0."))
                                    }
                                }
                                return yuv444Warnings.join("\n")
                            }
                            if (mode === StreamingPreferences.VM_YUV444) {
                                if (SystemProperties.isDarwin) {
                                    return qsTr("Uses native 4:4:4 when supported, or packed 10-bit HEVC YCoCg-R 4:4:4 via Metal.")
                                }
                                if (SystemProperties.clientOs === "windows") {
                                    return qsTr("Uses native 4:4:4 when supported, or packed 10-bit HEVC YCoCg-R 4:4:4 via D3D11VA.")
                                }
                                if (SystemProperties.clientOs === "linux") {
                                    return qsTr("Uses native 4:4:4 when supported, or packed 10-bit HEVC YCoCg-R 4:4:4 via Vulkan.")
                                }
                                return qsTr("Uses native 4:4:4 when supported (falls back to 4:2:0 on unsupported hosts).")
                            }
                            return qsTr("Standard 4:2:0 SDR streaming with lowest latency and bandwidth.")
                        }
                        actionText: {
                            if (hostMissingLossless || adaptiveNotDarwin || hostMissingAdaptive || clientMissingHdr) {
                                return qsTr("Use Standard for this PC")
                            }
                            if (yuv444CodecConflict) {
                                return qsTr("Use Automatic codec for this PC")
                            }
                            if (yuv444RendererConflict) {
                                return SystemProperties.isDarwin
                                    ? qsTr("Use Metal for this PC")
                                    : qsTr("Use Automatic renderer for this PC")
                            }
                            return ""
                        }
                        secondaryActionText: (yuv444CodecConflict && yuv444RendererConflict)
                                             ? (SystemProperties.isDarwin
                                                ? qsTr("Use Metal for this PC")
                                                : qsTr("Use Automatic renderer for this PC"))
                                             : ""
                        onActionTriggered: {
                            if (hostMissingLossless || adaptiveNotDarwin || hostMissingAdaptive || clientMissingHdr) {
                                pcSettingsDialog.videoModeOverride = StreamingPreferences.VM_STANDARD
                            } else if (yuv444CodecConflict) {
                                pcSettingsDialog.videoCodecOverride = StreamingPreferences.VCC_AUTO
                            } else if (yuv444RendererConflict) {
                                pcSettingsDialog.rendererOverride = SystemProperties.isDarwin
                                    ? StreamingPreferences.RS_METAL
                                    : StreamingPreferences.RS_AUTO
                            }
                        }
                        onSecondaryActionTriggered: {
                            pcSettingsDialog.rendererOverride = SystemProperties.isDarwin
                                ? StreamingPreferences.RS_METAL
                                : StreamingPreferences.RS_AUTO
                        }
                    }

                    ColumnLayout {
                        id: adaptiveToleranceGroup
                        Layout.fillWidth: true
                        Layout.leftMargin: 16
                        spacing: 4
                        visible: pcSettingsDialog.effectiveAdaptiveRefinement
                        enabled: !pcSettingsDialog.effectiveLosslessMode
                        opacity: enabled ? 1.0 : 0.45

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8

                            Label {
                                Layout.fillWidth: true
                                text: qsTr("Allowed color loss tolerance")
                                color: window.theme.textPrimary
                                wrapMode: Text.Wrap
                            }

                            Rectangle {
                                radius: 4
                                color: window.theme.accentHoverBg
                                border.width: 1
                                border.color: window.theme.border
                                implicitWidth: adaptiveToleranceBadgeLabel.implicitWidth + 12
                                implicitHeight: adaptiveToleranceBadgeLabel.implicitHeight + 4

                                Label {
                                    id: adaptiveToleranceBadgeLabel
                                    anchors.centerIn: parent
                                    textFormat: Text.PlainText
                                    text: pcSettingsDialog.adaptiveRefinementTolerance + "%"
                                    font.bold: true
                                    font.pointSize: 10
                                    color: window.theme.accent
                                }
                            }
                        }

                        Slider {
                            id: adaptiveToleranceSlider
                            Layout.fillWidth: true
                            from: 0
                            to: 10
                            stepSize: 1
                            snapMode: Slider.SnapAlways
                            value: pcSettingsDialog.adaptiveRefinementTolerance
                            onValueChanged: {
                                var rounded = Math.round(value)
                                if (pcSettingsDialog.adaptiveRefinementTolerance !== rounded) {
                                    pcSettingsDialog.adaptiveRefinementTolerance = rounded
                                }
                            }
                        }

                        Label {
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            font.pointSize: 10
                            color: window.theme.textSecondary
                            textFormat: Text.PlainText
                            text: {
                                var pct = pcSettingsDialog.adaptiveRefinementTolerance
                                var thresh = StreamingPreferences.adaptiveRefinementThresholdFromPercent(pct)
                                if (pcSettingsDialog.effectiveLosslessMode) {
                                    return qsTr("Overridden by Bit-exact lossless mode (RGB24) — full-frame lossless streaming is active.")
                                }
                                if (pct === 0) {
                                    return qsTr("0% (0/255) — Strict static lossless: refines every settled tile to bit-exact RGB24 (highest bandwidth).")
                                }
                                if (pct <= 3) {
                                    return qsTr("%1% (%2/255) — High precision: refines subtle gradients and anti-aliased edges.").arg(pct).arg(thresh)
                                }
                                if (pct === 4) {
                                    return qsTr("4% (10/255) — Balanced default: refines sharp colored text and UI while skipping smooth backgrounds.")
                                }
                                return qsTr("%1% (%2/255) — Bandwidth saver: refines only high-contrast colored text and UI edges.").arg(pct).arg(thresh)
                            }
                        }
                    }

                    Repeater {
                        model: [
                            { key: "videoDecoder", label: qsTr("Client video decoder"), rowVisible: true, isLosslessOnly: false },
                            { key: "videoCodec", label: qsTr("Video codec"), rowVisible: true, isLosslessOnly: false },
                            { key: "renderer", label: qsTr("Client renderer"), rowVisible: SystemProperties.isDarwin, isLosslessOnly: false },
                            { key: "losslessDecoder", label: qsTr("Lossless decoder"), rowVisible: pcSettingsDialog.effectiveLosslessMode, isLosslessOnly: true }
                        ]

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 3
                            visible: modelData.rowVisible
                            enabled: modelData.isLosslessOnly || !pcSettingsDialog.effectiveLosslessMode
                            opacity: enabled ? 1.0 : 0.45

                            readonly property string noteText: pcSettingsDialog.enumOverrideNote(
                                                                   modelData.key,
                                                                   pcSettingsDialog.effectiveHdr,
                                                                   pcSettingsDialog.effectiveAdaptiveRefinement,
                                                                   pcSettingsDialog.effectiveVideoDecoder,
                                                                   pcSettingsDialog.effectiveRenderer,
                                                                   pcSettingsDialog.effectiveLosslessMode,
                                                                   pcSettingsDialog.videoDecoderOverride,
                                                                   pcSettingsDialog.videoCodecOverride,
                                                                   pcSettingsDialog.rendererOverride)

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10

                                Label {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: modelData.label
                                    wrapMode: Text.Wrap
                                }

                                AutoResizingComboBox {
                                    id: enumOverrideCombo
                                    maximumWidth: 400
                                    textRole: "text"
                                    enabledRole: "itemEnabled"
                                    readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                                    readonly property int currentVal: pcSettingsDialog.enumValue(modelData.key)
                                    model: pcSettingsDialog.enumChoices(
                                               modelData.key,
                                               pcSettingsDialog.effectiveHdr,
                                               pcSettingsDialog.effectiveAdaptiveRefinement,
                                               pcSettingsDialog.effectiveVideoDecoder,
                                               pcSettingsDialog.effectiveRenderer,
                                               pcSettingsDialog.openGeneration)
                                    function syncIndex() {
                                        var targetVal = pcSettingsDialog.enumValue(modelData.key)
                                        var idx = 0
                                        for (var i = 0; i < model.length; i++) {
                                            if (model[i].val === targetVal) {
                                                idx = i
                                                break
                                            }
                                        }
                                        currentIndex = idx
                                        recalculateWidth()
                                    }
                                    Component.onCompleted: syncIndex()
                                    onDialogOpenGenChanged: syncIndex()
                                    onCurrentValChanged: syncIndex()
                                    onModelChanged: syncIndex()
                                    onActivated: function(idx) {
                                        var targetIdx = (idx !== undefined) ? idx : currentIndex
                                        if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                            return
                                        }
                                        if (currentIndex >= 0 && currentIndex < model.length) {
                                            pcSettingsDialog.setEnumValue(modelData.key, model[currentIndex].val)
                                        }
                                    }
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                visible: parent.noteText !== ""
                                wrapMode: Text.WordWrap
                                font.pointSize: 10
                                color: window.theme.infoText
                                textFormat: Text.PlainText
                                text: parent.noteText
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        enabled: (!pcSettingsDialog.capabilitiesKnown || pcSettingsDialog.supportsHostEncoder) && !pcSettingsDialog.effectiveLosslessMode
                        opacity: !pcSettingsDialog.effectiveLosslessMode ? 1.0 : 0.45

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Host video encoder")
                            wrapMode: Text.Wrap
                        }

                        AutoResizingComboBox {
                            id: pcHostEncoderComboBox
                            maximumWidth: 400
                            textRole: "text"
                            enabledRole: "itemEnabled"

                            function buildModel() {
                                var vaapiOk = pcSettingsDialog.isHostEncoderSupported(StreamingPreferences.HEC_HARDWARE_VAAPI)
                                var vulkanOk = pcSettingsDialog.isHostEncoderSupported(StreamingPreferences.HEC_HARDWARE_VULKAN)
                                var softwareOk = pcSettingsDialog.isHostEncoderSupported(StreamingPreferences.HEC_SOFTWARE)
                                return [
                                    {
                                        text: qsTr("Automatic (Host default)"),
                                        val: StreamingPreferences.HEC_AUTO,
                                        itemEnabled: true
                                    },
                                    {
                                        text: vaapiOk
                                              ? qsTr("Hardware (VAAPI / GPU)")
                                              : qsTr("Hardware (VAAPI / GPU) (Unsupported by host)"),
                                        val: StreamingPreferences.HEC_HARDWARE_VAAPI,
                                        itemEnabled: vaapiOk
                                    },
                                    {
                                        text: vulkanOk
                                              ? qsTr("Hardware (Vulkan)")
                                              : qsTr("Hardware (Vulkan) (Unsupported by host)"),
                                        val: StreamingPreferences.HEC_HARDWARE_VULKAN,
                                        itemEnabled: vulkanOk
                                    },
                                    {
                                        text: softwareOk
                                              ? qsTr("Software (CPU — enables YUV 4:4:4)")
                                              : qsTr("Software (CPU) (Unsupported by host)"),
                                        val: StreamingPreferences.HEC_SOFTWARE,
                                        itemEnabled: softwareOk
                                    }
                                ]
                            }

                            function syncIndex() {
                                var idx = 0
                                for (var i = 0; i < model.length; i++) {
                                    if (pcSettingsDialog.hostEncoderConfig === model[i].val) {
                                        idx = i
                                        break
                                    }
                                }
                                currentIndex = idx
                                recalculateWidth()
                            }

                            function rebuildAndSync() {
                                model = buildModel()
                                syncIndex()
                            }

                            model: buildModel()
                            Component.onCompleted: syncIndex()
                            onActivated: function(idx) {
                                var targetIdx = (idx !== undefined) ? idx : currentIndex
                                if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                    return
                                }
                                if (currentIndex >= 0 && currentIndex < model.length) {
                                    pcSettingsDialog.overriddenHostEncoderLabel = ""
                                    pcSettingsDialog.hostEncoderConfig = model[currentIndex].val
                                }
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        font.pointSize: 10
                        visible: pcSettingsDialog.overriddenHostEncoderLabel !== "" && !pcSettingsDialog.effectiveLosslessMode
                        color: window.theme.warningText
                        textFormat: Text.PlainText
                        text: qsTr("Previously saved %1 encoder is unsupported by this host; overridden to Automatic.").arg(pcSettingsDialog.overriddenHostEncoderLabel)
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        font.pointSize: 10
                        visible: !pcSettingsDialog.capabilitiesKnown ||
                                 pcSettingsDialog.effectiveLosslessMode ||
                                 !pcSettingsDialog.supportsHostEncoder ||
                                 (pcSettingsDialog.effectiveYuv444 &&
                                  !pcSettingsDialog.adaptiveRefinementWillActivate &&
                                  pcSettingsDialog.hostEncoderConfig === StreamingPreferences.HEC_SOFTWARE) ||
                                 (pcSettingsDialog.effectiveVideoMode === StreamingPreferences.VM_YUV444 &&
                                  !pcSettingsDialog.adaptiveRefinementWillActivate &&
                                  pcSettingsDialog.hostEncoderConfig === StreamingPreferences.HEC_HARDWARE_VULKAN)
                        color: (!pcSettingsDialog.capabilitiesKnown || pcSettingsDialog.effectiveLosslessMode)
                               ? window.theme.infoText
                               : (!pcSettingsDialog.supportsHostEncoder || pcSettingsDialog.hostEncoderConfig === StreamingPreferences.HEC_HARDWARE_VULKAN
                                  ? window.theme.warningText : window.theme.infoText)
                        textFormat: Text.PlainText
                        text: {
                            if (!pcSettingsDialog.capabilitiesKnown) {
                                return qsTr("Host is offline; encoder capabilities will be verified on connect.")
                            }
                            if (pcSettingsDialog.effectiveLosslessMode) {
                                return qsTr("Note: Lossy host video encoder selection is bypassed while Bit-exact lossless mode (RGB24) is active.")
                            }
                            if (!pcSettingsDialog.supportsHostEncoder) {
                                return qsTr("This host does not advertise per-session host encoder selection.")
                            }
                            if (pcSettingsDialog.hostEncoderConfig === StreamingPreferences.HEC_SOFTWARE) {
                                return qsTr("Host Software (CPU) encoder selected: uses native 4:4:4 directly (H.264 / HEVC).")
                            }
                            if (pcSettingsDialog.hostEncoderConfig === StreamingPreferences.HEC_HARDWARE_VULKAN) {
                                return qsTr("Packed hardware 4:4:4 requires Automatic or VAAPI host encoder; Vulkan host encoder falls back to 4:2:0 on hosts without native 4:4:4.")
                            }
                            return ""
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        visible: pcSettingsDialog.hasHostDisplayBackend && pcSettingsDialog.displayBackends.length > 1

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Display Backend (Linux)")
                            wrapMode: Text.Wrap
                        }

                        AutoResizingComboBox {
                            id: pcDisplayBackendComboBox
                            maximumWidth: 400
                            textRole: "text"
                            model: ListModel {
                                id: pcDisplayBackendListModel
                            }
                            onActivated: {
                                if (currentIndex >= 0 && currentIndex < pcDisplayBackendListModel.count) {
                                    pcSettingsDialog.selectedDisplayBackend = pcDisplayBackendListModel.get(currentIndex).backendId
                                    pcSettingsDialog.syncAdapterCombos()
                                }
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        font.pointSize: 10
                        color: window.theme.infoText
                        visible: pcSettingsDialog.hasHostDisplayBackend && pcSettingsDialog.displayBackends.length > 1
                        text: qsTr("Takes effect on the next stream launch. Switching between Wayland and X11 stops the previous desktop session and starts the selected one so only one session runs at a time; drag-and-drop falls back to Inbox on Wayland.")
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        visible: pcSettingsDialog.hasMultipleAdapters

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Host Encoder GPU")
                            wrapMode: Text.Wrap
                        }

                        AutoResizingComboBox {
                            id: pcAdapterComboBox
                            maximumWidth: 400
                            textRole: "text"
                            model: ListModel {
                                id: pcAdapterListModel
                            }
                            onActivated: {
                                if (currentIndex >= 0 && currentIndex < pcAdapterListModel.count) {
                                    pcSettingsDialog.selectedAdapterId = pcAdapterListModel.get(currentIndex).adapterId
                                }
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        visible: pcSettingsDialog.hasMultipleAdapters && pcSettingsDialog.hasHostCaptureAdapter

                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: pcSettingsDialog.effectiveDisplayBackend === "x11"
                                  ? qsTr("Host X11 / Capture GPU")
                                  : qsTr("Host Capture / Render GPU")
                            wrapMode: Text.Wrap

                            MouseArea {
                                id: captureGpuTipHover
                                anchors.fill: parent
                                hoverEnabled: true
                                acceptedButtons: Qt.NoButton
                            }
                            ToolTip.delay: 800
                            ToolTip.timeout: 7000
                            ToolTip.visible: captureGpuTipHover.containsMouse
                            ToolTip.text: pcSettingsDialog.effectiveDisplayBackend === "x11"
                                          ? qsTr("Controls KMS capture card and per-session app offload (DRI_PRIME / Vulkan) independently of the video encoder GPU. Shared X11 compositing stays on the host's (Active X11) GPU.")
                                          : qsTr("Controls KMS capture card and per-session app offload (DRI_PRIME / Vulkan) independently of the video encoder GPU.")
                        }

                        AutoResizingComboBox {
                            id: pcCaptureAdapterComboBox
                            maximumWidth: 400
                            textRole: "text"
                            model: ListModel {
                                id: pcCaptureAdapterListModel
                            }
                            onActivated: {
                                if (currentIndex >= 0 && currentIndex < pcCaptureAdapterListModel.count) {
                                    pcSettingsDialog.selectedCaptureAdapterId = pcCaptureAdapterListModel.get(currentIndex).adapterId
                                }
                            }
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        height: 1
                        color: window.theme.border
                    }

                    Label {
                        Layout.fillWidth: true
                        text: qsTr("Host Behavior (Overrides Global Settings)")
                        font.bold: true
                        color: window.theme.accent
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Host resolution matching")
                            wrapMode: Text.Wrap

                            MouseArea {
                                id: hostResTipHover
                                anchors.fill: parent
                                hoverEnabled: true
                                acceptedButtons: Qt.NoButton
                            }
                            ToolTip.delay: 800
                            ToolTip.timeout: 6000
                            ToolTip.visible: hostResTipHover.containsMouse
                            ToolTip.text: qsTr("Overrides the global host resolution matching and revert behavior for this PC.")
                        }

                        AutoResizingComboBox {
                            id: pcHostResolutionComboBox
                            maximumWidth: 260
                            textRole: "text"
                            enabledRole: "itemEnabled"
                            readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                            readonly property int globalMode: pcSettingsDialog.globalHostResolutionMode
                            readonly property bool adaptiveForcesMatch: pcSettingsDialog.effectiveAdaptiveRefinement && SystemProperties.isDarwin
                            readonly property int currentOverrideVal: pcSettingsDialog.hostResolutionModeOverride
                            model: [
                                {
                                    text: qsTr("Global Default (%1)").arg(pcSettingsDialog.hostResolutionShortLabel(globalMode)),
                                    val: -1,
                                    itemEnabled: true
                                },
                                {
                                    text: qsTr("Off (Keep host resolution)"),
                                    val: StreamingPreferences.HRM_OFF,
                                    itemEnabled: !adaptiveForcesMatch
                                },
                                {
                                    text: qsTr("Match while streaming (Keep after)"),
                                    val: StreamingPreferences.HRM_MATCH_KEEP,
                                    itemEnabled: true
                                },
                                {
                                    text: qsTr("Match & revert on disconnect"),
                                    val: StreamingPreferences.HRM_MATCH_REVERT,
                                    itemEnabled: true
                                }
                            ]
                            function syncIndex() {
                                var targetVal = pcSettingsDialog.hostResolutionModeOverride
                                var idx = 0
                                for (var i = 0; i < model.length; i++) {
                                    if (model[i].val === targetVal) {
                                        idx = i
                                        break
                                    }
                                }
                                currentIndex = idx
                                recalculateWidth()
                            }
                            Component.onCompleted: syncIndex()
                            onDialogOpenGenChanged: syncIndex()
                            onCurrentOverrideValChanged: syncIndex()
                            onModelChanged: syncIndex()
                            onActivated: function(idx) {
                                var targetIdx = (idx !== undefined) ? idx : currentIndex
                                if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {
                                    return
                                }
                                if (currentIndex >= 0 && currentIndex < model.length) {
                                    pcSettingsDialog.hostResolutionModeOverride = model[currentIndex].val
                                }
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        font.pointSize: 10
                        color: window.theme.infoText
                        textFormat: Text.PlainText
                        visible: pcSettingsDialog.effectiveAdaptiveRefinement &&
                                 SystemProperties.isDarwin &&
                                 pcSettingsDialog.effectiveHostResolutionMode === StreamingPreferences.HRM_OFF
                        text: qsTr("Overridden by Adaptive Lossless Text: host resolution is matched (& reverted on disconnect) so 1:1 RGB text tiles align with the video.")
                    }

                    Repeater {
                        model: [
                            { key: "muteHostSpeakers", label: qsTr("Mute host PC speakers while streaming") },
                            { key: "gameOptimizations", label: qsTr("Optimize game settings for streaming") },
                            { key: "quitAppAfter", label: qsTr("Quit app on host PC after ending stream") }
                        ]

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 10

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: modelData.label
                                wrapMode: Text.Wrap

                                MouseArea {
                                    id: behaviorTipHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    acceptedButtons: Qt.NoButton
                                }
                                ToolTip.delay: 800
                                ToolTip.timeout: 6000
                                ToolTip.visible: behaviorTipHover.containsMouse
                                ToolTip.text: pcSettingsDialog.overrideToolTip(modelData.key)
                            }

                            AutoResizingComboBox {
                                id: overrideCombo
                                maximumWidth: 260
                                readonly property bool globalVal: pcSettingsDialog.overrideGlobalDefault(modelData.key)
                                readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                                model: [
                                    qsTr("Global Default (%1)").arg(globalVal ? qsTr("On") : qsTr("Off")),
                                    qsTr("Enabled"),
                                    qsTr("Disabled")
                                ]
                                function syncIndex() {
                                    var s = pcSettingsDialog.overrideValue(modelData.key)
                                    currentIndex = s < 0 ? 0 : (s > 0 ? 1 : 2)
                                }
                                Component.onCompleted: {
                                    syncIndex()
                                    recalculateWidth()
                                }
                                onDialogOpenGenChanged: {
                                    syncIndex()
                                    recalculateWidth()
                                }
                                onModelChanged: {
                                    syncIndex()
                                    recalculateWidth()
                                }
                                onActivated: {
                                    var nextState = (currentIndex === 0) ? -1 : (currentIndex === 1 ? 1 : 0)
                                    pcSettingsDialog.setOverrideValue(modelData.key, nextState)
                                }
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: qsTr("Keyboard shortcut translation")
                            wrapMode: Text.Wrap
                        }

                        AutoResizingComboBox {
                            id: pcShortcutTranslationComboBox
                            maximumWidth: 260
                            textRole: "text"
                            readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                            readonly property int currentVal: pcSettingsDialog.shortcutTranslationOverride
                            model: (SystemProperties.isDarwin ||
                                    StreamingPreferences.shortcutTranslationMode === StreamingPreferences.STM_SWAP_CMD_CTRL ||
                                    pcSettingsDialog.shortcutTranslationOverride === StreamingPreferences.STM_SWAP_CMD_CTRL)
                                   ? [
                                         { text: qsTr("Global Default (%1)").arg(pcSettingsDialog.shortcutTranslationShortLabel(StreamingPreferences.shortcutTranslationMode)), val: -1 },
                                         { text: qsTr("Match remote OS (Idiomatic)"), val: StreamingPreferences.STM_AUTO },
                                         { text: qsTr("Off (Raw passthrough)"), val: StreamingPreferences.STM_OFF },
                                         { text: qsTr("Swap Command & Control (Legacy)"), val: StreamingPreferences.STM_SWAP_CMD_CTRL }
                                     ]
                                   : [
                                         { text: qsTr("Global Default (%1)").arg(pcSettingsDialog.shortcutTranslationShortLabel(StreamingPreferences.shortcutTranslationMode)), val: -1 },
                                         { text: qsTr("Match remote OS (Idiomatic)"), val: StreamingPreferences.STM_AUTO },
                                         { text: qsTr("Off (Raw passthrough)"), val: StreamingPreferences.STM_OFF }
                                     ]
                            function syncIndex() {
                                var target = pcSettingsDialog.shortcutTranslationOverride
                                var idx = 0
                                for (var i = 0; i < model.length; i++) {
                                    if (model[i].val === target) {
                                        idx = i
                                        break
                                    }
                                }
                                currentIndex = idx
                                recalculateWidth()
                            }
                            Component.onCompleted: syncIndex()
                            onDialogOpenGenChanged: syncIndex()
                            onCurrentValChanged: syncIndex()
                            onModelChanged: syncIndex()
                            onActivated: {
                                if (currentIndex >= 0 && currentIndex < model.length) {
                                    pcSettingsDialog.shortcutTranslationOverride = model[currentIndex].val
                                }
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: qsTr("Remote OS for shortcuts")
                            wrapMode: Text.Wrap
                        }

                        AutoResizingComboBox {
                            id: pcHostOsComboBox
                            maximumWidth: 260
                            textRole: "text"
                            readonly property int dialogOpenGen: pcSettingsDialog.openGeneration
                            readonly property string currentVal: pcSettingsDialog.hostOsOverride
                            model: [
                                { text: qsTr("Auto-detect (%1)").arg(pcSettingsDialog.hostOsShortLabel(pcSettingsDialog.detectedHostOs)), val: "" },
                                { text: "Linux", val: "linux" },
                                { text: "Windows", val: "windows" },
                                { text: "macOS", val: "macos" }
                            ]
                            function syncIndex() {
                                var target = pcSettingsDialog.hostOsOverride
                                var idx = 0
                                for (var i = 0; i < model.length; i++) {
                                    if (model[i].val === target) {
                                        idx = i
                                        break
                                    }
                                }
                                currentIndex = idx
                                recalculateWidth()
                            }
                            Component.onCompleted: syncIndex()
                            onDialogOpenGenChanged: syncIndex()
                            onCurrentValChanged: syncIndex()
                            onModelChanged: syncIndex()
                            onActivated: {
                                if (currentIndex >= 0 && currentIndex < model.length) {
                                    pcSettingsDialog.hostOsOverride = model[currentIndex].val
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    NavigableDialog {
        id: renamePcDialog
        property string label: qsTr("Enter the new name for this PC:")
        property string originalName
        property int pcIndex : -1;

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
                computerModel.renameComputer(pcIndex, editText.text)
            }
        }

        ColumnLayout {
            Label {
                textFormat: Text.PlainText
                text: renamePcDialog.label
                font.bold: true
            }

            TextField {
                id: editText
                placeholderText: renamePcDialog.originalName
                Layout.fillWidth: true
                focus: true

                Keys.onReturnPressed: {
                    renamePcDialog.accept()
                }

                Keys.onEnterPressed: {
                    renamePcDialog.accept()
                }
            }
        }
    }

    NavigableMessageDialog {
        id: showPcDetailsDialog
        property string pcDetails : "";
        text: showPcDetailsDialog.pcDetails
        imageSrc: window.tintedUrl(window.theme.accent, "res/baseline-help_outline-24px.svg")
        standardButtons: Dialog.Ok
    }

    ScrollBar.vertical: ScrollBar {}
}
