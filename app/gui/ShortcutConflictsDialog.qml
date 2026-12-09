import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

import ShortcutConflictsController 1.0
import StreamingPreferences 1.0
import SystemProperties 1.0

NavigableDialog {
    id: dialogRoot

    property bool launchMode: false
    property string targetHostOs: ""
    property string targetHostFingerprint: ""
    property bool showTier4: false

    signal continueStreamRequested()

    title: qsTr("Keyboard Shortcuts & OS Conflicts")
    standardButtons: Dialog.NoButton
    width: Math.min(680, (typeof window !== "undefined" ? window.width - 40 : 640))
    height: Math.min(620, (typeof window !== "undefined" ? window.height - 40 : 580))

    function prettyOs(osStr) {
        switch (osStr) {
        case "macos": return "macOS"
        case "linux": return "Linux"
        case "windows": return "Windows"
        default: return qsTr("Unknown")
        }
    }

    function modeLabel(modeInt) {
        switch (modeInt) {
        case StreamingPreferences.STM_AUTO: return qsTr("Match remote OS (Idiomatic)")
        case StreamingPreferences.STM_SWAP_CMD_CTRL: return qsTr("Swap Command & Control (Legacy)")
        default: return qsTr("Off (Raw passthrough)")
        }
    }

    onOpened: {
        showTier4 = false
        ShortcutConflictsController.refresh(targetHostOs, targetHostFingerprint)
        ShortcutConflictsController.startLivePolling()
    }

    onClosed: {
        ShortcutConflictsController.stopLivePolling()
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 10

        // Status summary header card
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: summaryCol.implicitHeight + 16
            radius: 6
            color: (typeof window !== "undefined" && window.theme) ? window.theme.bgHeader : "#f4f6f8"
            border.width: 1
            border.color: (typeof window !== "undefined" && window.theme) ? window.theme.border : "#d0d7de"

            ColumnLayout {
                id: summaryCol
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 10
                spacing: 6

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8

                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("%1 -> %2  (%3)")
                              .arg(prettyOs(ShortcutConflictsController.clientOs))
                              .arg(prettyOs(ShortcutConflictsController.hostOs))
                              .arg(modeLabel(ShortcutConflictsController.effectiveMode))
                        font.bold: true
                        font.pointSize: 11
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.textPrimary : "#1f2328"
                        wrapMode: Text.Wrap
                    }

                    Label {
                        visible: ShortcutConflictsController.activeFixableCount === 0
                        textFormat: Text.PlainText
                        text: qsTr("No blocking conflicts")
                        font.pointSize: 10
                        font.bold: true
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.successText : "#1a7f37"
                    }

                    Label {
                        visible: ShortcutConflictsController.activeFixableCount > 0
                        textFormat: Text.PlainText
                        text: qsTr("%1 conflict(s)").arg(ShortcutConflictsController.activeFixableCount)
                        font.pointSize: 10
                        font.bold: true
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.warningText : "#9a6700"
                    }
                }

                // macOS Accessibility live status & quick controls
                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8
                    visible: SystemProperties.isDarwin

                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: ShortcutConflictsController.accessibilityGranted
                              ? qsTr("Focused-window system shortcut capture (Accessibility): Active")
                              : qsTr("Focused-window system shortcut capture (Accessibility): Permission needed for Ctrl+Space, Ctrl+Arrow, Ctrl+Tab, Mission Control, Screenshots")
                        font.pointSize: 10
                        color: ShortcutConflictsController.accessibilityGranted
                               ? ((typeof window !== "undefined" && window.theme) ? window.theme.successText : "#1a7f37")
                               : ((typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a")
                        wrapMode: Text.Wrap
                    }

                    Button {
                        visible: !ShortcutConflictsController.accessibilityGranted
                        text: qsTr("Grant Accessibility...")
                        font.pointSize: 10
                        onClicked: ShortcutConflictsController.applyFix("request_mac_accessibility")
                    }

                    Button {
                        text: qsTr("Keyboard Settings...")
                        font.pointSize: 10
                        onClicked: ShortcutConflictsController.applyFix("open_mac_keyboard_settings")
                    }
                }

                Label {
                    visible: SystemProperties.isDarwin &&
                             ShortcutConflictsController.isAdHocSigned &&
                             !ShortcutConflictsController.accessibilityGranted
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: qsTr("Note: This development/ad-hoc build may require removing & re-adding Moonlight in Privacy & Security -> Accessibility after rebuilding.")
                    font.pointSize: 9
                    color: (typeof window !== "undefined" && window.theme) ? window.theme.warningText : "#9a6700"
                    wrapMode: Text.Wrap
                }

                Label {
                    visible: SystemProperties.isDarwin && ShortcutConflictsController.secureEventInputActive
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: qsTr("Secure Keyboard Entry is enabled in another Mac app (e.g. a password prompt or terminal), temporarily preventing macOS shortcut capture.")
                    font.pointSize: 9
                    color: (typeof window !== "undefined" && window.theme) ? window.theme.warningText : "#9a6700"
                    wrapMode: Text.Wrap
                }
            }
        }

        Flickable {
            id: listFlickable
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            contentWidth: width
            contentHeight: cardsColumn.implicitHeight
            boundsBehavior: Flickable.StopAtBounds

            ScrollBar.vertical: ScrollBar {}

            ColumnLayout {
                id: cardsColumn
                width: listFlickable.width - 12
                spacing: 8

                Repeater {
                    model: ShortcutConflictsController.conflictsModel

                    Rectangle {
                        readonly property bool isTier4: modelData.tier === 4
                        visible: !isTier4
                        Layout.fillWidth: true
                        implicitHeight: isTier4 ? 0 : (cardLayout.implicitHeight + 14)
                        radius: 6
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.bgSurface : "#ffffff"
                        border.width: 1
                        border.color: modelData.runtimeObserved
                                      ? ((typeof window !== "undefined" && window.theme) ? window.theme.warningText : "#9a6700")
                                      : ((typeof window !== "undefined" && window.theme) ? window.theme.border : "#d0d7de")

                        ColumnLayout {
                            id: cardLayout
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.margins: 8
                            spacing: 4

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                Label {
                                    textFormat: Text.PlainText
                                    text: modelData.chordDisplay
                                    font.bold: true
                                    font.pointSize: 10
                                    color: (typeof window !== "undefined" && window.theme) ? window.theme.textPrimary : "#1f2328"
                                }

                                Label {
                                    textFormat: Text.PlainText
                                    text: qsTr("(%1)").arg(modelData.osOwner)
                                    font.pointSize: 9
                                    color: (typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a"
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                }

                                Label {
                                    visible: modelData.runtimeObserved
                                    textFormat: Text.PlainText
                                    text: qsTr("Intercepted in stream")
                                    font.pointSize: 9
                                    font.bold: true
                                    color: (typeof window !== "undefined" && window.theme) ? window.theme.warningText : "#9a6700"
                                }

                                Label {
                                    visible: modelData.resolved && !modelData.optInCapture
                                    textFormat: Text.PlainText
                                    text: qsTr("Active")
                                    font.pointSize: 9
                                    font.bold: true
                                    color: (typeof window !== "undefined" && window.theme) ? window.theme.successText : "#1a7f37"
                                }

                                Label {
                                    visible: modelData.optInCapture && modelData.enabledByUser && modelData.resolved
                                    textFormat: Text.PlainText
                                    text: qsTr("Captured")
                                    font.pointSize: 9
                                    font.bold: true
                                    color: (typeof window !== "undefined" && window.theme) ? window.theme.successText : "#1a7f37"
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: qsTr("Remote: %1").arg(modelData.intendedRemoteAction)
                                font.pointSize: 9
                                color: (typeof window !== "undefined" && window.theme) ? window.theme.textPrimary : "#1f2328"
                                wrapMode: Text.Wrap
                            }

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: modelData.details
                                font.pointSize: 9
                                color: (typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a"
                                wrapMode: Text.Wrap
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10

                                CheckBox {
                                    visible: modelData.optInCapture
                                    text: qsTr("Capture for remote PC while focused")
                                    font.pointSize: 9
                                    checked: modelData.enabledByUser
                                    onToggled: {
                                        if (modelData.id === "macos.app_switcher") {
                                            ShortcutConflictsController.setMacCaptureCmdTab(checked)
                                        } else if (modelData.id === "macos.spotlight") {
                                            ShortcutConflictsController.setMacCaptureCmdSpace(checked)
                                        }
                                    }
                                }

                                CheckBox {
                                    visible: !modelData.optInCapture
                                    text: qsTr("Keep local (ignore warning)")
                                    font.pointSize: 9
                                    checked: modelData.ignored
                                    onToggled: {
                                        ShortcutConflictsController.setConflictIgnored(modelData.id, modelData.snoozeFingerprint, checked)
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                Button {
                                    id: cardFixButton
                                    visible: !modelData.resolved && modelData.fixAction.length > 0 &&
                                             (!modelData.optInCapture || modelData.enabledByUser)
                                    text: modelData.fixLabel
                                    font.pointSize: 9
                                    contentItem: Label {
                                        text: cardFixButton.text
                                        textFormat: Text.PlainText
                                        font: cardFixButton.font
                                        color: cardFixButton.enabled ? cardFixButton.Material.foreground : cardFixButton.Material.hintTextColor
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                    onClicked: ShortcutConflictsController.applyFix(modelData.fixAction)
                                }
                            }
                        }
                    }
                }

                // Tier 4 collapsible section (OS-reserved shortcuts)
                Button {
                    id: tier4ToggleButton
                    text: dialogRoot.showTier4
                          ? qsTr("Hide shortcuts always reserved by your OS")
                          : qsTr("Show shortcuts always reserved by your OS")
                    font.pointSize: 9
                    flat: true
                    contentItem: Label {
                        text: tier4ToggleButton.text
                        textFormat: Text.PlainText
                        font: tier4ToggleButton.font
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a"
                    }
                    onClicked: dialogRoot.showTier4 = !dialogRoot.showTier4
                }

                Repeater {
                    model: ShortcutConflictsController.conflictsModel

                    Rectangle {
                        readonly property bool showCard: dialogRoot.showTier4 && modelData.tier === 4
                        visible: showCard
                        Layout.fillWidth: true
                        implicitHeight: showCard ? (tier4Layout.implicitHeight + 12) : 0
                        radius: 6
                        color: (typeof window !== "undefined" && window.theme) ? window.theme.bgHeader : "#f4f6f8"
                        border.width: 1
                        border.color: (typeof window !== "undefined" && window.theme) ? window.theme.border : "#d0d7de"

                        ColumnLayout {
                            id: tier4Layout
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.margins: 8
                            spacing: 2

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: qsTr("%1 (%2)").arg(modelData.chordDisplay).arg(modelData.osOwner)
                                font.bold: true
                                font.pointSize: 9
                                color: (typeof window !== "undefined" && window.theme) ? window.theme.textPrimary : "#1f2328"
                                wrapMode: Text.Wrap
                            }

                            Label {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: modelData.details
                                font.pointSize: 9
                                color: (typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a"
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            text: qsTr("Always available in stream: Ctrl+Alt+Shift+Z (release input), Ctrl+Alt+Shift+T (toggle translation), Ctrl+Alt+Shift+Q (disconnect).")
            font.pointSize: 9
            color: (typeof window !== "undefined" && window.theme) ? window.theme.textSecondary : "#57606a"
            wrapMode: Text.Wrap
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Button {
                text: qsTr("Re-check")
                onClicked: ShortcutConflictsController.refresh(targetHostOs, targetHostFingerprint)
            }

            Item { Layout.fillWidth: true }

            Button {
                visible: dialogRoot.launchMode
                text: qsTr("Cancel")
                onClicked: dialogRoot.reject()
            }

            Button {
                visible: dialogRoot.launchMode
                highlighted: true
                text: qsTr("Continue to Stream")
                onClicked: {
                    dialogRoot.accept()
                    dialogRoot.continueStreamRequested()
                }
            }

            Button {
                visible: !dialogRoot.launchMode
                highlighted: true
                text: qsTr("Done")
                onClicked: dialogRoot.accept()
            }
        }
    }
}
